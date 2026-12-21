#pragma once

#include "common/child_process.hpp"
#include "common/posix_utils.hpp"
#include "xgshell/protocol/block_codec.hpp"
#include "xgshell/protocol/jpeg_codec.hpp"
#include "xgshell/protocol/transfer.hpp"

#include <atomic>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace xgshell::server {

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

    [[nodiscard]] std::uint32_t wire_bytes() const noexcept {
        return compressed_size ? compressed_size : decoded_bytes();
    }
};

// Isolates blocking Xlib capture and compression in a child owned solely by this bridge.
class CaptureBridge {
public:
    explicit CaptureBridge(protocol::ReservationPool pool) : pool_(std::move(pool)) {}
    ~CaptureBridge();
    bool start(const common::SessionResources& resources, const protocol::Profile& profile,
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
    common::OwnedProcess child_;
    int pipe_ = -1;
    common::EventFd ready_wake_;
    common::EventFd cmd_wake_;
    unsigned error_code_ = 13;
    bool allow_lz4_ = false;
    bool allow_zstd_ = false;
    bool allow_zstd_delta_ = false;
    bool allow_pipelined_ = false;
    bool allow_jpeg_ = false;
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

}  // namespace xgshell::server
