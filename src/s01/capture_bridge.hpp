#pragma once

#include "s01/child_process.hpp"
#include "s01/unique_fd.hpp"
#include "xgshell/protocol/jpeg_codec.hpp"
#include "xgshell/protocol/lz4_blocks.hpp"
#include "xgshell/protocol/transfer.hpp"

#include <atomic>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>

namespace xgshell::s01 {

struct DamageRect {
    std::uint32_t x, y, width, height;
};

struct CapturedWindow {
    protocol::Reservation charge;
    std::string pixels;
    std::uint64_t id = 0, epoch = 0, capture = 0;
    std::uint32_t width = 0, height = 0, stride = 0, managed = 0;
    std::int32_t x = 0, y = 0;
    std::uint8_t format = 0, role = 0;
    bool can_close = false, cursor = false;
    protocol::MediaCodec codec = protocol::MediaCodec::Raw;
    std::uint32_t compressed_size = 0;
    std::uint64_t refresh = 0;
    std::uint64_t generation = 0, sequence = 0;
    std::uint64_t owner = 0;
    std::string title;
    bool active = true, counted = true, modal = false;
    protocol::Opcode event = protocol::Opcode::Offer;
    std::string payload;
    std::vector<DamageRect> regions;

    [[nodiscard]] std::uint32_t decoded_bytes() const noexcept {
        if (cursor) return stride * height;
        if (regions.empty()) return stride * height;
        const std::uint32_t channels = format + 2U;
        std::uint64_t sum = 0;
        for (const auto& r : regions) sum += static_cast<std::uint64_t>(r.width) * channels * r.height;
        return static_cast<std::uint32_t>(sum);
    }
};

// Isolates blocking Xlib capture in a child owned solely by this bridge.
class CaptureBridge {
public:
    explicit CaptureBridge(protocol::ReservationPool pool) : pool_(std::move(pool)) {}
    ~CaptureBridge();
    bool start(const SessionResources& resources, const protocol::Profile& profile,
               bool allow_lz4, bool allow_zstd, bool allow_zstd_delta, bool allow_pipelined,
               int quota_fd, bool allow_jpeg = false);
    void set_quality(const protocol::ParsedQualityConfig& cfg);
    bool trigger_full_resync();
    bool step();
    bool stop();
    std::optional<CapturedWindow> take();
    bool command(protocol::Opcode opcode, std::string_view bytes);
    int pipe_fd() const noexcept { return pipe_; }
    int ready_wake_fd() const noexcept { return ready_wake_.fd(); }
    void drain_ready_wake() const noexcept { ready_wake_.drain(); }
    void notify_ready_wake() const noexcept { ready_wake_.notify(); }
    int cmd_wake_fd() const noexcept { return cmd_wake_.fd(); }
    void drain_cmd_wake() const noexcept { cmd_wake_.drain(); }
    void notify_cmd_wake() const noexcept { cmd_wake_.notify(); }
    unsigned error_code() const { return error_code_; }
    unsigned managed() const { return managed_.load(); }
private:
    protocol::ReservationPool pool_;
    protocol::Profile profile_{protocol::reference_profile};
    OwnedProcess child_;
    int pipe_ = -1;
    EventFd ready_wake_;
    EventFd cmd_wake_;
    unsigned error_code_ = 13;
    std::uint32_t compression_limit_ = 0;
    bool allow_lz4_ = false;
    bool allow_zstd_ = false;
    bool allow_zstd_delta_ = false;
    bool allow_pipelined_ = false;
    bool allow_jpeg_ = false;
    protocol::ParsedQualityConfig quality_cfg_{0, 82, 200};
    struct MotionState {
        std::chrono::steady_clock::time_point last_large{};
        std::chrono::steady_clock::time_point settle_due{};
        std::uint64_t epoch = 0;
        std::uint64_t generation = 0;
        unsigned streak = 0;
        bool needs_settle = false;
    };
    protocol::BlockCompressor compressor_;
    std::map<std::uint64_t, MotionState> motion_;
    std::optional<CapturedWindow> incoming_;
    std::size_t received_ = 0;
    std::mutex mutex_;
    std::deque<CapturedWindow> completed_;
    std::deque<std::string> commands_;
    std::atomic<unsigned> managed_{0};
};

int run_capture_source();
std::string window_created(const CapturedWindow& window);
std::string window_geometry(const CapturedWindow& window);
std::string window_count(const CapturedWindow& window);
std::string image_offer(const CapturedWindow& window, std::uint64_t transfer = 1, std::uint64_t generation = 1,
                       std::uint64_t sequence = 0);

}  // namespace xgshell::s01
