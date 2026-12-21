#include "xgshell/protocol/jpeg_codec.hpp"
#include "bytes.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifdef XGSHELL_HAVE_JPEG
#include <jpeglib.h>
#endif

namespace xgshell::protocol {
namespace {

constexpr unsigned max_jpeg_lanes = 4;
constexpr unsigned min_parallel_height = 480;

// Dynamic work-stealing pool reused across 1080p/4K motion frames without preemption stalls.
class JpegPool {
public:
    JpegPool() noexcept {
        const unsigned hw = std::thread::hardware_concurrency();
        max_lanes_ = std::clamp(hw ? hw : 1U, 1U, max_jpeg_lanes);
    }
    ~JpegPool() {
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

    template <typename Fn>
    void run(unsigned lanes, Fn&& fn) {
        if (lanes <= 1U) {
            fn(0);
            return;
        }
        std::unique_lock<std::mutex> call_lock(call_mutex_, std::try_to_lock);
        if (!call_lock.owns_lock()) {
            for (unsigned i = 0; i < lanes; ++i) fn(i);
            return;
        }
        const unsigned need = std::min(lanes, max_lanes_) - 1U;
        while (threads_.size() < need) {
            threads_.emplace_back([this] { loop(); });
        }
        auto job = std::make_shared<WorkItem>();
        job->total = lanes;
        job->pending.store(lanes, std::memory_order_relaxed);
        job->exec = [](void* ctx, unsigned idx) { (*static_cast<Fn*>(ctx))(idx); };
        job->ctx = &fn;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_job_ = job;
            ++gen_;
        }
        cv_.notify_all();
        drain(*job);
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
    struct WorkItem {
        std::atomic<unsigned> next{0};
        std::atomic<unsigned> pending{0};
        unsigned total = 0;
        void (*exec)(void*, unsigned) = nullptr;
        void* ctx = nullptr;
    };

    void drain(WorkItem& job) {
        for (;;) {
            const unsigned idx = job.next.fetch_add(1U, std::memory_order_acq_rel);
            if (idx >= job.total) return;
            job.exec(job.ctx, idx);
            if (job.pending.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
                std::lock_guard<std::mutex> lock(done_mutex_);
                done_cv_.notify_one();
            }
        }
    }

    void loop() {
        std::size_t seen = 0;
        for (;;) {
            std::shared_ptr<WorkItem> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [&] { return gen_ != seen; });
                seen = gen_;
                if (stop_) return;
                job = active_job_;
            }
            if (job) drain(*job);
        }
    }

    std::mutex call_mutex_;
    std::mutex mutex_;
    std::mutex done_mutex_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    std::vector<std::thread> threads_;
    std::shared_ptr<WorkItem> active_job_;
    unsigned max_lanes_ = 1;
    std::size_t gen_ = 0;
    bool stop_ = false;
};

JpegPool& jpeg_pool() noexcept {
    static JpegPool pool;
    return pool;
}

#ifdef XGSHELL_HAVE_JPEG

struct SafeJpegError {
    jpeg_error_mgr pub;
    std::jmp_buf env;
};

void jpeg_error_exit(j_common_ptr cinfo) {
    auto* err = reinterpret_cast<SafeJpegError*>(cinfo->err);
    std::longjmp(err->env, 1);
}

void jpeg_output_noop(j_common_ptr) {}

struct ThreadCompress {
    jpeg_compress_struct cinfo{};
    SafeJpegError jerr{};
    unsigned char* buf = nullptr;
    unsigned long cap = 0;
    bool created = false;
    ~ThreadCompress() {
        if (created) jpeg_destroy_compress(&cinfo);
        std::free(buf);
    }
    bool ensure() noexcept {
        if (!buf) {
            cap = 131072UL;
            buf = static_cast<unsigned char*>(std::malloc(cap));
            if (!buf) cap = 0;
        }
        if (created) return true;
        cinfo.err = jpeg_std_error(&jerr.pub);
        jerr.pub.error_exit = jpeg_error_exit;
        jerr.pub.output_message = jpeg_output_noop;
        if (setjmp(jerr.env)) {
            jpeg_destroy_compress(&cinfo);
            created = false;
            return false;
        }
        jpeg_create_compress(&cinfo);
        created = true;
        return true;
    }
};

struct ThreadDecompress {
    jpeg_decompress_struct dinfo{};
    SafeJpegError jerr{};
    bool created = false;
    ~ThreadDecompress() {
        if (created) jpeg_destroy_decompress(&dinfo);
    }
    bool ensure() noexcept {
        if (created) return true;
        dinfo.err = jpeg_std_error(&jerr.pub);
        jerr.pub.error_exit = jpeg_error_exit;
        jerr.pub.output_message = jpeg_output_noop;
        if (setjmp(jerr.env)) {
            jpeg_destroy_decompress(&dinfo);
            created = false;
            return false;
        }
        jpeg_create_decompress(&dinfo);
        created = true;
        return true;
    }
};

bool encode_one_rgb24(const unsigned char* src, std::uint32_t w, std::uint32_t h,
                      std::uint32_t stride, int quality, std::string& out) {
    if (!src || !w || !h || stride < w * 3U) return false;
    thread_local ThreadCompress tls;
    if (!tls.ensure()) return false;

    unsigned char* orig_buf = tls.buf;
    unsigned char* mem_buf = tls.buf;
    unsigned long mem_size = tls.cap;
    if (setjmp(tls.jerr.env)) {
        jpeg_abort_compress(&tls.cinfo);
        if (mem_buf != orig_buf) std::free(mem_buf);
        return false;
    }

    jpeg_mem_dest(&tls.cinfo, &mem_buf, &mem_size);
    tls.cinfo.image_width = w;
    tls.cinfo.image_height = h;
    tls.cinfo.input_components = 3;
    tls.cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&tls.cinfo);
    tls.cinfo.dct_method = JDCT_IFAST;
    jpeg_set_quality(&tls.cinfo, std::clamp(quality, 40, 95), TRUE);
    tls.cinfo.comp_info[0].h_samp_factor = 2;
    tls.cinfo.comp_info[0].v_samp_factor = 2;
    tls.cinfo.comp_info[1].h_samp_factor = 1;
    tls.cinfo.comp_info[1].v_samp_factor = 1;
    tls.cinfo.comp_info[2].h_samp_factor = 1;
    tls.cinfo.comp_info[2].v_samp_factor = 1;

    jpeg_start_compress(&tls.cinfo, TRUE);
    // Batch 16 scanlines (1 MCU row) per call to cut libjpeg dispatch overhead.
    std::array<JSAMPROW, 16> rows{};
    while (tls.cinfo.next_scanline < tls.cinfo.image_height) {
        const unsigned rem = tls.cinfo.image_height - tls.cinfo.next_scanline;
        const unsigned batch = std::min<unsigned>(16U, rem);
        for (unsigned r = 0; r < batch; ++r) {
            rows[r] = const_cast<unsigned char*>(
                src + static_cast<std::size_t>(tls.cinfo.next_scanline + r) * stride);
        }
        jpeg_write_scanlines(&tls.cinfo, rows.data(), batch);
    }
    jpeg_finish_compress(&tls.cinfo);

    // Retain grown buffer for reuse without leaking the previous allocation.
    if (mem_buf != orig_buf) {
        std::free(orig_buf);
        tls.buf = mem_buf;
        tls.cap = std::max(mem_size, tls.cap);
    }
    if (!mem_buf || mem_size == 0) return false;
    out.resize_and_overwrite(4U + mem_size, [&](char* dst, std::size_t) noexcept {
        const auto len32 = static_cast<std::uint32_t>(mem_size);
        dst[0] = static_cast<char>((len32 >> 24) & 0xFFU);
        dst[1] = static_cast<char>((len32 >> 16) & 0xFFU);
        dst[2] = static_cast<char>((len32 >> 8) & 0xFFU);
        dst[3] = static_cast<char>(len32 & 0xFFU);
        std::memcpy(dst + 4U, mem_buf, mem_size);
        return 4U + mem_size;
    });
    return true;
}

bool decode_one_rgb24(const unsigned char* src, std::size_t len, unsigned char* dst,
                      std::uint32_t expected_w, std::uint32_t expected_h, std::uint32_t stride) {
    if (!src || !len || !dst || !expected_w || !expected_h || stride < expected_w * 3U) return false;
    thread_local ThreadDecompress tls;
    if (!tls.ensure()) return false;

    if (setjmp(tls.jerr.env)) {
        jpeg_abort_decompress(&tls.dinfo);
        return false;
    }

    jpeg_mem_src(&tls.dinfo, src, static_cast<unsigned long>(len));
    if (jpeg_read_header(&tls.dinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_abort_decompress(&tls.dinfo);
        return false;
    }
    tls.dinfo.out_color_space = JCS_RGB;
    tls.dinfo.dct_method = JDCT_IFAST;
    tls.dinfo.do_fancy_upsampling = FALSE;
    jpeg_start_decompress(&tls.dinfo);

    if (tls.dinfo.output_width != expected_w || tls.dinfo.output_height != expected_h ||
        tls.dinfo.output_components != 3) {
        jpeg_abort_decompress(&tls.dinfo);
        return false;
    }
    std::array<JSAMPROW, 16> rows{};
    while (tls.dinfo.output_scanline < tls.dinfo.output_height) {
        const unsigned rem = tls.dinfo.output_height - tls.dinfo.output_scanline;
        const unsigned batch = std::min<unsigned>(16U, rem);
        for (unsigned r = 0; r < batch; ++r) {
            rows[r] = dst + static_cast<std::size_t>(tls.dinfo.output_scanline + r) * stride;
        }
        jpeg_read_scanlines(&tls.dinfo, rows.data(), batch);
    }
    jpeg_finish_decompress(&tls.dinfo);
    return true;
}

struct StripPlan {
    std::uint32_t y = 0;
    std::uint32_t h = 0;
};

unsigned plan_strips(std::uint32_t full_height, unsigned lanes, std::array<StripPlan, max_jpeg_lanes>& out) noexcept {
    if (lanes <= 1U || full_height < min_parallel_height) {
        out[0] = {0, full_height};
        return 1U;
    }
    // Align internal strip cuts to 16-row MCU boundaries for zero seam artifacts.
    const std::uint32_t base = ((full_height / lanes) + 15U) & ~15U;
    unsigned count = 0;
    std::uint32_t y = 0;
    while (y < full_height && count < lanes) {
        const std::uint32_t h = (count + 1U == lanes) ? (full_height - y) : std::min(base, full_height - y);
        if (h == 0) break;
        out[count++] = {y, h};
        y += h;
    }
    return count;
}

#endif

}  // namespace

bool jpeg_available() noexcept {
#ifdef XGSHELL_HAVE_JPEG
    return true;
#else
    return false;
#endif
}

std::optional<CompressedBlocks> jpeg_compress_rgb24(
    std::string_view raw,
    std::uint32_t full_width,
    std::uint32_t full_height,
    const std::vector<JpegRect>& regions,
    int quality,
    std::size_t encoded_limit,
    const ReservationPool& pool) {
#ifdef XGSHELL_HAVE_JPEG
    if (raw.empty() || encoded_limit == 0) return {};

    std::string out;
    if (regions.empty()) {
        const std::uint32_t stride = full_width * 3U;
        if (static_cast<std::uint64_t>(stride) * full_height != raw.size()) return {};
        auto& pool_workers = jpeg_pool();
        std::array<StripPlan, max_jpeg_lanes> strips{};
        const unsigned count = plan_strips(full_height, pool_workers.max_lanes(), strips);

        std::array<std::string, max_jpeg_lanes> parts{};
        std::array<bool, max_jpeg_lanes> ok{};
        pool_workers.run(count, [&](unsigned lane) {
            const auto& st = strips[lane];
            const auto* ptr = reinterpret_cast<const unsigned char*>(
                raw.data() + static_cast<std::size_t>(st.y) * stride);
            ok[lane] = encode_one_rgb24(ptr, full_width, st.h, stride, quality, parts[lane]);
        });
        std::size_t total = 2U;
        for (unsigned i = 0; i < count; ++i) {
            if (!ok[i]) return {};
            total += parts[i].size();
        }
        if (total > encoded_limit || total * 10U >= raw.size() * 8U) return {};
        auto charge = pool.reserve(std::max(total, std::string{}.capacity()));
        if (!charge) return {};
        std::string tight;
        try {
            tight.reserve(total);
            tight.resize_and_overwrite(total, [&](char* dst, std::size_t) noexcept {
                dst[0] = static_cast<char>(count >> 8);
                dst[1] = static_cast<char>(count & 0xFFU);
                std::size_t off = 2U;
                for (unsigned i = 0; i < count; ++i) {
                    std::memcpy(dst + off, parts[i].data(), parts[i].size());
                    off += parts[i].size();
                }
                return off;
            });
        } catch (const std::bad_alloc&) {
            return {};
        }
        if (tight.capacity() > charge.bytes()) {
            charge = pool.reserve(tight.capacity());
            if (!charge) return {};
        }
        return CompressedBlocks{std::move(charge), std::move(tight), MediaCodec::Jpeg};
    } else {
        const std::size_t count = regions.size();
        if (count > 64U) return {};
        out.reserve(std::min<std::size_t>(raw.size() / 2U + 64U, encoded_limit));
        append(out, static_cast<std::uint16_t>(count));
        std::string part;
        std::size_t offset = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const auto& r = regions[i];
            const std::uint64_t bytes = static_cast<std::uint64_t>(r.stride) * r.height;
            if (bytes == 0 || bytes > raw.size() - offset) return {};
            if (!encode_one_rgb24(reinterpret_cast<const unsigned char*>(raw.data() + offset),
                                  r.width, r.height, r.stride, quality, part)) {
                return {};
            }
            out.append(part);
            offset += static_cast<std::size_t>(bytes);
            if (out.size() > encoded_limit || out.size() * 10U >= raw.size() * 8U) return {};
        }
        if (offset != raw.size()) return {};
    }

    if (out.empty() || out.size() > encoded_limit) return {};
    auto charge = pool.reserve(std::max(out.size(), std::string{}.capacity()));
    if (!charge) return {};
    std::string tight;
    try {
        tight.reserve(out.size());
        tight.resize_and_overwrite(out.size(), [&](char* dst, std::size_t n) noexcept {
            std::memcpy(dst, out.data(), n);
            return n;
        });
    } catch (const std::bad_alloc&) {
        return {};
    }
    if (tight.capacity() > charge.bytes()) {
        charge = pool.reserve(tight.capacity());
        if (!charge) return {};
    }
    return CompressedBlocks{std::move(charge), std::move(tight), MediaCodec::Jpeg};
#else
    (void)raw; (void)full_width; (void)full_height; (void)regions;
    (void)quality; (void)encoded_limit; (void)pool;
    return {};
#endif
}

bool jpeg_decompress_rgb24(
    std::string_view encoded,
    std::string& decoded,
    std::uint32_t full_width,
    std::uint32_t full_height,
    const std::vector<JpegRect>& regions,
    std::size_t encoded_limit) {
#ifdef XGSHELL_HAVE_JPEG
    if (encoded.empty() || encoded.size() > encoded_limit || decoded.empty()) return false;
    Reader reader(encoded);
    const auto count = reader.u16();

    if (regions.empty()) {
        if (count == 0 || count > max_jpeg_lanes) return false;
        const std::uint32_t stride = full_width * 3U;
        if (static_cast<std::uint64_t>(stride) * full_height != decoded.size()) return false;

        std::array<StripPlan, max_jpeg_lanes> strips{};
        if (count == 1U) {
            strips[0] = {0, full_height};
        } else {
            const unsigned planned = plan_strips(full_height, count, strips);
            if (planned != count) return false;
        }
        std::array<std::string_view, max_jpeg_lanes> chunks{};
        for (unsigned i = 0; i < count; ++i) {
            const auto len = reader.u32();
            if (len == 0 || len > encoded.size()) return false;
            chunks[i] = reader.take(len);
            if (chunks[i].size() != len) return false;
        }
        if (!reader.done()) return false;

        std::array<bool, max_jpeg_lanes> ok{};
        jpeg_pool().run(count, [&](unsigned lane) {
            const auto& st = strips[lane];
            auto* dst = reinterpret_cast<unsigned char*>(
                decoded.data() + static_cast<std::size_t>(st.y) * stride);
            ok[lane] = decode_one_rgb24(reinterpret_cast<const unsigned char*>(chunks[lane].data()),
                                        chunks[lane].size(), dst, full_width, st.h, stride);
        });
        for (unsigned i = 0; i < count; ++i) {
            if (!ok[i]) return false;
        }
        return true;
    }

    if (count != regions.size() || count > 64U) return false;
    std::size_t dst_offset = 0;
    for (std::size_t i = 0; i < regions.size(); ++i) {
        const auto chunk_len = reader.u32();
        if (chunk_len == 0 || chunk_len > encoded.size()) return false;
        const auto chunk = reader.take(chunk_len);
        if (chunk.size() != chunk_len) return false;
        const auto& r = regions[i];
        const std::uint64_t bytes = static_cast<std::uint64_t>(r.stride) * r.height;
        if (bytes == 0 || bytes > decoded.size() - dst_offset) return false;
        if (!decode_one_rgb24(reinterpret_cast<const unsigned char*>(chunk.data()), chunk.size(),
                              reinterpret_cast<unsigned char*>(decoded.data() + dst_offset),
                              r.width, r.height, r.stride)) {
            return false;
        }
        dst_offset += static_cast<std::size_t>(bytes);
    }
    return reader.done() && dst_offset == decoded.size();
#else
    (void)encoded; (void)decoded; (void)full_width; (void)full_height;
    (void)regions; (void)encoded_limit;
    return false;
#endif
}

}  // namespace xgshell::protocol
