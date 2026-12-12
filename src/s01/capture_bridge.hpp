#pragma once

#include "s01/child_process.hpp"
#include "xgshell/protocol/transfer.hpp"

#include <atomic>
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
    bool can_close = false;
    std::optional<DamageRect> region;
};

// The Xlib subprocess may block. Only this bridge's parent owns its PID,
// bounded reader and cleanup. A new image is pulled only after settlement.
class CaptureBridge {
public:
    explicit CaptureBridge(protocol::ReservationPool pool) : pool_(std::move(pool)) {}
    ~CaptureBridge();
    bool start(const SessionResources& resources);
    bool step();
    bool stop();
    std::optional<CapturedWindow> take();
    bool retired() const;
    void request_close() { close_ = true; }
    void request_update(bool full) { update_ = full ? 'F' : 'U'; }
private:
    protocol::ReservationPool pool_;
    OwnedProcess child_;
    int pipe_ = -1;
    std::string header_;
    std::optional<CapturedWindow> incoming_;
    std::size_t received_ = 0;
    mutable std::mutex mutex_;
    std::optional<CapturedWindow> completed_;
    bool retired_ = false;
    std::atomic<bool> close_{false};
    std::atomic<char> update_{0};
};

int run_capture_source();
std::string window_created(const CapturedWindow& window);
std::string window_geometry(const CapturedWindow& window);
std::string window_count(const CapturedWindow& window);
std::string raw_offer(const CapturedWindow& window, std::uint64_t transfer = 1, std::uint64_t generation = 1,
                       std::uint64_t sequence = 0);

}  // namespace xgshell::s01
