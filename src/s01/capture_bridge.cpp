#include "s01/capture_bridge.hpp"

#include "protocol/bytes.hpp"
#include "xgshell/s03/full_capture.hpp"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace xgshell::s01 {
namespace {

using namespace std::chrono_literals;
using namespace protocol;
constexpr std::size_t header_bytes = 71;

bool write_all(std::string_view bytes) {
    while (!bytes.empty()) {
        const auto n = ::send(STDOUT_FILENO, bytes.data(), bytes.size(), MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

std::uint8_t role(s02::WindowRole role) {
    switch (role) {
    case s02::WindowRole::Normal: return 1;
    case s02::WindowRole::Dialog: return 2;
    case s02::WindowRole::Utility: return 3;
    case s02::WindowRole::Toolbar: return 4;
    case s02::WindowRole::TearOffMenu: return 5;
    default: return 0;
    }
}

std::string local_header(const s02::WindowRecord& window, const s03::FullImage& image, std::size_t count) {
    std::string bytes("XGC1");
    append(bytes, image.lifetime());
    append(bytes, image.epoch());
    append(bytes, image.serial());
    append(bytes, static_cast<std::uint32_t>(image.width()));
    append(bytes, static_cast<std::uint32_t>(image.height()));
    append(bytes, static_cast<std::uint32_t>(image.stride()));
    append(bytes, static_cast<std::uint32_t>(count));
    append(bytes, static_cast<std::uint32_t>(window.observation.geometry.x));
    append(bytes, static_cast<std::uint32_t>(window.observation.geometry.y));
    append(bytes, static_cast<std::uint8_t>(image.format() == s03::PixelFormat::Rgb24 ? 1 : 2));
    append(bytes, role(window.role));
    append(bytes, static_cast<std::uint8_t>(window.observation.supports_delete));
    const auto rect = image.region().value_or(s02::Rect{});
    append(bytes, static_cast<std::uint32_t>(rect.x));
    append(bytes, static_cast<std::uint32_t>(rect.y));
    append(bytes, rect.width);
    append(bytes, rect.height);
    return bytes;
}

bool parse_header(std::string_view header, CapturedWindow& window) {
    Reader reader(header);
    if (reader.take(4) != "XGC1") return false;
    window.id = reader.u64();
    window.epoch = reader.u64();
    window.capture = reader.u64();
    window.width = reader.u32();
    window.height = reader.u32();
    window.stride = reader.u32();
    window.managed = reader.u32();
    window.x = static_cast<std::int32_t>(reader.i32());
    window.y = static_cast<std::int32_t>(reader.i32());
    window.format = reader.u8();
    window.role = reader.u8();
    const auto close = reader.u8();
    window.can_close = close == 1;
    const DamageRect rect{reader.u32(), reader.u32(), reader.u32(), reader.u32()};
    if (rect.width || rect.height || rect.x || rect.y) {
        if (!rect.width || !rect.height || rect.x >= window.width || rect.y >= window.height ||
            rect.width > window.width - rect.x || rect.height > window.height - rect.y) return false;
        window.region = rect;
    }
    const auto width = window.region ? rect.width : window.width;
    const auto height = window.region ? rect.height : window.height;
    return reader.done() && close <= 1 && window.id && window.epoch && window.capture &&
        window.width && window.height && window.width <= reference_profile.axis &&
        window.height <= reference_profile.axis && window.managed &&
        window.managed <= reference_profile.managed && window.role >= 1 && window.role <= 5 &&
        (window.format == 1 || window.format == 2) && window.stride == width * (window.format + 2U) &&
        static_cast<std::uint64_t>(window.width) * window.height <= reference_profile.area &&
        static_cast<std::uint64_t>(window.stride) * height <= reference_profile.encoded;
}

std::string event_for(std::uint64_t event, const CapturedWindow& window) {
    std::string bytes;
    append(bytes, event);
    append(bytes, window.id);
    append(bytes, window.epoch);
    return bytes;
}

}  // namespace

int run_capture_source() {
    auto observer = s02::X11WindowObserver::open(std::getenv("DISPLAY"));
    if (!observer) return 6;
    s03::CaptureStatus status{};
    auto capture = s03::FullCapture::open(*observer, ReservationPool(80U * 1024U * 1024U), status);
    if (!capture) return status == s03::CaptureStatus::Unsupported ? 13 : 6;
    std::optional<s02::WindowRecord> chosen;
    char update = 0;
    std::optional<std::chrono::steady_clock::time_point> full_due;
    const auto publish = [&](const s02::WindowRecord& item, const s03::FullImage& image) {
        const auto& payload = image.pixels();
        return write_all(local_header(item, image, observer->registry().managed_count())) &&
            write_all({reinterpret_cast<const char*>(payload.data()), payload.size()});
    };
    for (;;) {
        if (full_due && std::chrono::steady_clock::now() >= *full_due) return 6;
        if (!observer->poll()) return 6;
        if (!observer->has_pending_updates()) {
            if (chosen) {
                const auto current = observer->registry().find_lifetime(chosen->lifetime_id);
                if (!current || current->geometry_epoch != chosen->geometry_epoch ||
                    current->state != s02::WindowState::Normal || !current->observation.mapped) {
                    // The resize and remap lifecycle is handled in M4-04.
                    return write_all("D") ? 0 : 6;
                }
                char action = 0;
                const auto size = ::recv(STDIN_FILENO, &action, 1, MSG_DONTWAIT);
                if (size == 0) return 0;
                if (size == 1) {
                    if (action == 'C') observer->request_close(current->lifetime_id);
                    else if (action == 'F' || action == 'U') update = action;
                }
                if (update) {
                    if (update == 'F' && !full_due) full_due = std::chrono::steady_clock::now() + 10s;
                    auto result = update == 'F' ? capture->capture(current->lifetime_id, current->geometry_epoch)
                                               : capture->capture_changes(current->lifetime_id, current->geometry_epoch);
                    if (result.image) {
                        if (!publish(*current, *result.image)) return 6;
                        update = 0;
                        full_due.reset();
                    } else if (result.status != s03::CaptureStatus::Unchanged) {
                        // A failed region read may already have cleared damage.
                        // Recover with a new baseline before offering more changes.
                        if (update == 'F' && result.status != s03::CaptureStatus::Busy) return 6;
                        update = 'F';
                    }
                }
            } else {
                for (const auto& item : observer->registry().live_records()) {
                    if (!item.counted || !role(item.role) || item.state != s02::WindowState::Normal ||
                        !item.observation.mapped) continue;
                    if (capture->track_damage(item.lifetime_id, item.geometry_epoch) != s03::CaptureStatus::Captured) continue;
                    const auto result = capture->capture(item.lifetime_id, item.geometry_epoch);
                    if (!result.image) continue;
                    if (!publish(item, *result.image)) return 6;
                    chosen = item;
                    break;
                }
            }
        }
        std::this_thread::sleep_for(15ms);
    }
}

CaptureBridge::~CaptureBridge() { stop(); }

bool CaptureBridge::start(const SessionResources& resources) {
    int fds[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) return false;
    child_.kind = ProcessKind::Xvfb;
    child_.label = "capture helper";
    const ChildStreams streams{fds[1], fds[1], STDERR_FILENO};
    const bool started = spawn_child(child_, {"/proc/self/exe", "--capture-first-v1"},
        {{"DISPLAY", resources.display}, {"XAUTHORITY", resources.xauthority}}, -1, -1, nullptr, &streams);
    ::close(fds[1]);
    if (started) pipe_ = fds[0];
    else ::close(fds[0]);
    return started;
}

bool CaptureBridge::step() {
    if (pipe_ < 0) return false;
    if (close_.exchange(false)) {
        const auto n = ::send(pipe_, "C", 1, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) close_ = true;
        else if (n != 1) return false;
    }
    if (const char action = update_.exchange(0)) {
        const auto n = ::send(pipe_, &action, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
            char expected = 0;
            update_.compare_exchange_strong(expected, action);
        } else if (n != 1) return false;
    }
    char buffer[65536];
    const auto n = ::recv(pipe_, buffer, sizeof(buffer), MSG_DONTWAIT);
    if (n < 0) return errno == EINTR || errno == EAGAIN;
    if (n == 0) return false;
    std::string_view bytes(buffer, static_cast<std::size_t>(n));
    if (!incoming_ && header_.empty() && bytes == "D") {
        std::lock_guard<std::mutex> lock(mutex_);
        retired_ = true;
        return true;
    }
    if (!incoming_) {
        const auto used = std::min(header_bytes - header_.size(), bytes.size());
        header_.append(bytes.substr(0, used));
        bytes.remove_prefix(used);
        if (header_.size() != header_bytes) return true;
        incoming_.emplace();
        if (!parse_header(header_, *incoming_)) return false;
        header_.clear();
        const auto height = incoming_->region ? incoming_->region->height : incoming_->height;
        const auto size = static_cast<std::size_t>(incoming_->stride) * height;
        // Charge the local assembly before reading its contents.
        incoming_->charge = pool_.reserve(std::max(size, std::string{}.capacity()));
        if (!incoming_->charge) return false;
        incoming_->pixels.resize(size);
        if (incoming_->pixels.capacity() > incoming_->charge.bytes()) return false;
    }
    if (incoming_) {
        const auto size = std::min(incoming_->pixels.size() - received_, bytes.size());
        std::memcpy(incoming_->pixels.data() + received_, bytes.data(), size);
        received_ += size;
        bytes.remove_prefix(size);
        if (received_ == incoming_->pixels.size()) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (completed_) return false;
            completed_ = std::move(incoming_);
            incoming_.reset();
            received_ = 0;
        }
    }
    if (bytes.empty()) return true;
    if (bytes != "D") return false;
    std::lock_guard<std::mutex> lock(mutex_);
    retired_ = true;
    return true;
}

bool CaptureBridge::stop() {
    if (pipe_ >= 0) {
        ::close(pipe_);
        pipe_ = -1;
    }
    return child_.pid <= 0 || !stop_child(child_, 300, 1000);
}

std::optional<CapturedWindow> CaptureBridge::take() {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::exchange(completed_, std::nullopt);
}

bool CaptureBridge::retired() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return retired_;
}

std::string window_created(const CapturedWindow& window) {
    auto bytes = event_for(1, window);
    append(bytes, window.role);
    append(bytes, std::uint8_t{1}); // Active.
    append(bytes, static_cast<std::uint16_t>(5 | (window.can_close ? 8 : 0)));
    append(bytes, std::uint64_t{0});
    append(bytes, std::uint64_t{0});
    for (int i = 0; i < 5; ++i) append(bytes, std::uint32_t{0}); // Anchor and stack.
    append(bytes, std::uint8_t{0}); // Unknown grab.
    append(bytes, std::uint8_t{0});
    constexpr std::string_view title = "XGshell remote window";
    append(bytes, static_cast<std::uint16_t>(title.size()));
    bytes.append(title);
    append(bytes, std::uint16_t{0});
    return bytes;
}

std::string window_geometry(const CapturedWindow& window) {
    auto bytes = event_for(2, window);
    append(bytes, static_cast<std::uint32_t>(window.x));
    append(bytes, static_cast<std::uint32_t>(window.y));
    append(bytes, window.width);
    append(bytes, window.height);
    append(bytes, window.width);
    append(bytes, window.height);
    return bytes;
}

std::string window_count(const CapturedWindow& window) {
    std::string bytes;
    append(bytes, std::uint64_t{3});
    append(bytes, window.managed);
    return bytes;
}

std::string raw_offer(const CapturedWindow& window, std::uint64_t transfer, std::uint64_t generation,
                       std::uint64_t sequence) {
    std::string bytes;
    append(bytes, transfer);
    append(bytes, static_cast<std::uint8_t>(window.region ? MediaKind::Region : MediaKind::Full));
    append(bytes, std::uint8_t{0});
    append(bytes, std::uint16_t{0});
    const auto size = window.stride * (window.region ? window.region->height : window.height);
    append(bytes, size);
    append(bytes, size);
    append(bytes, window.id);
    append(bytes, window.epoch);
    append(bytes, generation);
    append(bytes, sequence);
    append(bytes, window.capture);
    if (!window.region) append(bytes, std::uint64_t{0}); // Automatic baseline, no manual request.
    append(bytes, window.width);
    append(bytes, window.height);
    if (const auto& rect = window.region) {
        append(bytes, window.format);
        append(bytes, std::uint16_t{1});
        append(bytes, rect->x);
        append(bytes, rect->y);
        append(bytes, rect->width);
        append(bytes, rect->height);
    }
    append(bytes, window.stride);
    if (!window.region) append(bytes, window.format);
    return bytes;
}

}  // namespace xgshell::s01
