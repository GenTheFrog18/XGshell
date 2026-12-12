#pragma once

#include "s01/child_process.hpp"
#include "xgshell/protocol/transfer.hpp"

#include <atomic>
#include <mutex>
#include <deque>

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
    std::uint32_t compressed_size = 0;
    std::uint64_t refresh = 0;
    std::uint64_t generation = 0, sequence = 0;
    std::uint64_t owner = 0;
    std::string title;
    bool active = true, counted = true, modal = false;
    protocol::Opcode event = protocol::Opcode::Offer;
    std::string payload;
    std::optional<DamageRect> region;
};

// The Xlib subprocess may block. Only this bridge's parent owns its PID,
// bounded reader and cleanup. A new image is pulled only after settlement.
class CaptureBridge {
public:
    explicit CaptureBridge(protocol::ReservationPool pool) : pool_(std::move(pool)) {}
    ~CaptureBridge();
    bool start(const SessionResources& resources, std::uint32_t compression_limit, int quota_fd);
    bool step();
    bool stop();
    std::optional<CapturedWindow> take();
    bool command(protocol::Opcode opcode, std::string_view bytes);
    unsigned error_code() const { return error_code_; }
    unsigned managed() const { return managed_.load(); }
private:
    protocol::ReservationPool pool_;
    OwnedProcess child_;
    int pipe_ = -1;
    unsigned error_code_ = 13;
    std::uint32_t compression_limit_ = 0;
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
