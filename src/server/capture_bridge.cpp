#include "server/capture_bridge.hpp"
#include "common/host_quota.hpp"
#include "transport/recovery_episode.hpp"

#include "protocol/bytes.hpp"
#include "xgshell/protocol/block_codec.hpp"
#include "xgshell/server/screen_capture.hpp"
#include "server/display_input.hpp"
#include <X11/extensions/Xfixes.h>
#include <algorithm>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace xgshell::server {
namespace {

using common::ChildStreams;
using common::HostQuota;
using common::OwnedProcess;
using common::ProcessKind;
using common::SessionResources;
using common::UniqueFd;
using common::adopt_above_stderr;
using common::capture_media_mib;
using common::make_exact_buffer;
using common::spawn_child;
using common::stop_child;
using transport::RecoveryEpisode;
using namespace std::chrono_literals;
using namespace protocol;
constexpr std::size_t packet_size = 65536;
constexpr std::size_t large_frame_bytes = 131072;
constexpr unsigned max_window_small_in_flight = 12;
constexpr unsigned max_video_in_flight = 3;

bool write_all(std::string_view bytes) {
    while (!bytes.empty()) {
        const auto n = ::send(STDOUT_FILENO, bytes.data(), std::min(packet_size, bytes.size()), MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

bool send_frame_packet(std::string& header, std::string_view payload) {
    if (header.size() + payload.size() <= packet_size) {
        header.append(payload);
        return write_all(header);
    }
    return write_all(header) && write_all(payload);
}

std::uint8_t role(WindowRole role) {
    switch (role) {
    case WindowRole::Normal: return 1;
    case WindowRole::Dialog: return 2;
    case WindowRole::Utility: return 3;
    case WindowRole::Toolbar: return 4;
    case WindowRole::TearOffMenu: return 5;
    case WindowRole::Popup: return 6;
    case WindowRole::Tooltip: return 7;
    case WindowRole::Splash: return 8;
    default: return 0;
    }
}

std::string local_header(const WindowRecord& window, const FullImage& image, std::size_t count,
                         const std::vector<Rect>* override_regions = nullptr) {
    std::string bytes("XGC3");
    append(bytes, image.lifetime());
    append(bytes, image.epoch());
    append(bytes, image.serial());
    append(bytes, static_cast<std::uint32_t>(image.width()));
    append(bytes, static_cast<std::uint32_t>(image.height()));
    append(bytes, static_cast<std::uint32_t>(image.stride()));
    append(bytes, static_cast<std::uint32_t>(count));
    append(bytes, static_cast<std::uint32_t>(window.observation.geometry.x));
    append(bytes, static_cast<std::uint32_t>(window.observation.geometry.y));
    append(bytes, static_cast<std::uint8_t>(image.format() == PixelFormat::Rgb24 ? 1 : 2));
    append(bytes, role(window.role));
    append(bytes, static_cast<std::uint8_t>(window.observation.supports_delete));
    const auto& regions = override_regions ? *override_regions : image.regions();
    append(bytes, static_cast<std::uint16_t>(regions.size()));
    for (const auto& rect : regions) {
        append(bytes, static_cast<std::uint32_t>(rect.x));
        append(bytes, static_cast<std::uint32_t>(rect.y));
        append(bytes, rect.width);
        append(bytes, rect.height);
    }
    return bytes;
}

Rect union_rect(const Rect& a, const Rect& b) noexcept {
    const int x0 = std::min(a.x, b.x);
    const int y0 = std::min(a.y, b.y);
    const int x1 = std::max(a.x + static_cast<int>(a.width), b.x + static_cast<int>(b.width));
    const int y1 = std::max(a.y + static_cast<int>(a.height), b.y + static_cast<int>(b.height));
    return {x0, y0, static_cast<unsigned>(x1 - x0), static_cast<unsigned>(y1 - y0)};
}

// Splits one large video rect into up to 4 MCU-aligned strips for 4-core parallel JPEG encode/decode.
void split_video_strips(const Rect& r, std::vector<Rect>& out) {
    out.clear();
    const unsigned lanes = std::clamp(std::thread::hardware_concurrency(), 1U, 4U);
    if (lanes <= 1U || r.height < 480U || static_cast<std::uint64_t>(r.width) * r.height < 307200ULL) {
        out.push_back(r);
        return;
    }
    const unsigned base = ((r.height / lanes) + 15U) & ~15U;
    unsigned y = 0;
    while (y < r.height && out.size() < lanes) {
        const unsigned h = (out.size() + 1U == lanes) ? (r.height - y) : std::min(base, r.height - y);
        if (h == 0) break;
        out.push_back({r.x, r.y + static_cast<int>(y), r.width, h});
        y += h;
    }
}

bool codec_allowed(MediaCodec codec, bool allow_lz4, bool allow_zstd,
                   bool allow_zstd_delta, bool allow_jpeg) noexcept {
    switch (codec) {
    case MediaCodec::Raw: return true;
    case MediaCodec::Lz4: return allow_lz4;
    case MediaCodec::Zstd: return allow_zstd;
    case MediaCodec::ZstdDelta: return allow_zstd_delta;
    case MediaCodec::Jpeg: return allow_jpeg;
    }
    return false;
}

bool parse_header(std::string_view packet, const protocol::Profile& profile,
                  bool allow_lz4, bool allow_zstd, bool allow_zstd_delta, bool allow_jpeg,
                  CapturedWindow& window, std::string_view& inline_payload) {
    inline_payload = {};
    Reader reader(packet);
    const auto magic = reader.take(4);
    if (magic == "XGCU") {
        window.cursor = true;
        window.id = window.capture = reader.u64();
        window.width = reader.u16();
        window.height = reader.u16();
        window.stride = window.width * 4;
        window.x = reader.u16();
        window.y = reader.u16();
        window.codec = MediaCodec::Raw;
        window.compressed_size = 0;
        const auto expected = static_cast<std::size_t>(window.stride) * window.height;
        const auto rem = reader.remaining();
        if (!reader.ok() || !window.id || !window.width || !window.height ||
            window.width > 256 || window.height > 256 ||
            static_cast<unsigned>(window.x) >= window.width ||
            static_cast<unsigned>(window.y) >= window.height) return false;
        if (rem != 0 && rem != expected) return false;
        if (rem == expected) inline_payload = reader.take(rem);
        return reader.done();
    }
    if (magic != "XGC3") return false;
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
    const auto rect_count = reader.u16();
    if (!reader.ok() || rect_count > profile.regions) return false;
    const std::uint32_t channels = window.format + 2U;
    std::uint64_t total_bytes = 0;
    window.regions.clear();
    window.regions.reserve(rect_count);
    for (unsigned i = 0; i < rect_count; ++i) {
        const DamageRect rect{reader.u32(), reader.u32(), reader.u32(), reader.u32()};
        if (!reader.ok() || !rect.width || !rect.height || rect.x >= window.width || rect.y >= window.height ||
            rect.width > window.width - rect.x || rect.height > window.height - rect.y) return false;
        window.regions.push_back(rect);
        total_bytes += static_cast<std::uint64_t>(rect.width) * channels * rect.height;
    }
    window.generation = reader.u64();
    window.sequence = reader.u64();
    window.refresh = reader.u64();
    const auto codec_raw = reader.u8();
    const auto payload_size = reader.u32();
    if (!reader.ok()) return false;
    if (codec_raw > static_cast<std::uint8_t>(MediaCodec::Jpeg)) return false;
    window.codec = static_cast<MediaCodec>(codec_raw);
    if (!codec_allowed(window.codec, allow_lz4, allow_zstd, allow_zstd_delta, allow_jpeg)) return false;

    const bool full = window.regions.empty();
    if (full) {
        if (window.stride != window.width * channels) return false;
        total_bytes = static_cast<std::uint64_t>(window.stride) * window.height;
    }
    const auto max_decoded = std::min(profile.decoded, profile.encoded);
    if (close > 1 || !window.id || !window.epoch || !window.capture ||
        !window.width || !window.height || window.width > profile.axis || window.height > profile.axis ||
        window.managed > profile.managed || window.role < 1 || window.role > 8 ||
        (window.format != 1 && window.format != 2) ||
        static_cast<std::uint64_t>(window.width) * window.height > profile.area ||
        total_bytes == 0 || total_bytes > max_decoded) {
        return false;
    }
    if (window.codec == MediaCodec::Raw) {
        if (payload_size != total_bytes) return false;
        window.compressed_size = 0;
    } else {
        if (payload_size == 0 || payload_size > profile.encoded) return false;
        window.compressed_size = payload_size;
    }
    const auto rem = reader.remaining();
    if (rem != 0 && rem != payload_size) return false;
    if (rem == payload_size) inline_payload = reader.take(rem);
    return reader.done();
}

std::string event_for(std::uint64_t event, const CapturedWindow& window) {
    std::string bytes;
    append(bytes, event);
    append(bytes, window.id);
    append(bytes, window.epoch);
    return bytes;
}

struct HelperCodecs {
    bool allow_lz4 = false;
    bool allow_zstd = false;
    bool allow_zstd_delta = false;
    bool allow_pipelined = false;
    bool allow_jpeg = false;
};

struct MotionState {
    std::chrono::steady_clock::time_point last_large{};
    std::chrono::steady_clock::time_point settle_due{};
    unsigned streak = 0;
    bool needs_settle = false;
    bool settle_ready = false;
    std::optional<Rect> lossy_bounds;
};

struct Source {
    CapturedWindow window;
    std::uint64_t context = 0;
    bool full = true, presented = false;
    unsigned in_flight = 0;
    unsigned large_in_flight = 0;
    std::deque<bool> in_flight_large;
    bool full_in_flight = false;
    std::uint64_t in_flight_epoch = 0;
    RecoveryEpisode recovery;
    MotionState motion;
};

bool notify(Opcode opcode, std::string_view payload) {
    std::string packet;
    append(packet, static_cast<std::uint16_t>(opcode));
    packet.append(payload);
    return write_all(packet);
}

bool reply(Opcode opcode, std::uint64_t request, unsigned result, unsigned code) {
    std::string bytes;
    append(bytes, request);
    append(bytes, static_cast<std::uint8_t>(result));
    append(bytes, static_cast<std::uint16_t>(code));
    return notify(opcode, bytes);
}

class DisplaySession {
public:
    DisplaySession(X11WindowObserver& observer, FullCapture& capture,
                   ReservationPool pool, const Profile& profile, HelperCodecs codecs)
        : observer_(observer), capture_(capture), pool_(std::move(pool)), input_(observer),
          profile_(profile), codecs_(codecs) {
        observer_.checked_request(0, [&](Display* d) {
            XFixesSelectCursorInput(d, static_cast<Window>(observer_.root()), XFixesDisplayCursorNotifyMask);
        });
        const int cursor_event = capture_.fixes_event_base() + XFixesCursorNotify;
        observer_.on_cursor_event([this, cursor_event](const XEvent& ev) {
            if (ev.type == cursor_event) cursor_dirty_ = true;
        });
    }
    ~DisplaySession() { observer_.on_cursor_event({}); }

    int run() {
        if (!input_.supported()) return 11;
        for (;;) {
            if (!observer_.poll()) {
                input_.mark_disconnected();
                return 6;
            }
            bool did_work = false;
            if (!observer_.has_pending_updates()) {
                if (!reconcile()) return 6;
                check_motion_settle();
                for (int i = 0; i < 32; ++i) {
                    char packet[128];
                    const auto n = ::recv(STDIN_FILENO, packet, sizeof(packet), MSG_DONTWAIT);
                    if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
                    if (!n) return 0;
                    if (n < 2 || !command({packet, static_cast<std::size_t>(n)})) return 11;
                    did_work = true;
                }
                const auto slots = std::max<std::uint32_t>(1, profile_.slots);
                if (total_in_flight_ < slots) {
                    if (!cursor_pending_ && !after_cursor_) {
                        if (!sample_cursor()) return 13;
                        if (cursor_pending_) did_work = true;
                    }
                    after_cursor_ = cursor_pending_;
                    while (total_in_flight_ < slots) {
                        bool emitted = false;
                        if (!capture_next(emitted)) return 13;
                        if (!emitted) break;
                        did_work = true;
                    }
                }
            }
            if (did_work || observer_.has_pending_updates()) continue;
            pollfd fds[] = {
                {ConnectionNumber(observer_.display()), POLLIN, 0},
                {STDIN_FILENO, POLLIN, 0},
            };
            const int timeout_ms = (any_recovery_active() || any_settle_pending()) ? 20 : 50;
            const int ready = ::poll(fds, 2, timeout_ms);
            if (ready < 0 && errno != EINTR) return 6;
        }
    }

private:
    bool publish(Opcode opcode, const std::string& body) {
        std::string packet;
        append(packet, ++event_);
        packet.append(body, 8);
        return notify(opcode, packet);
    }

    bool reconcile_input(std::uint64_t window_id) {
        if (input_.release_window(window_id)) return true;
        notify(Opcode::Error, {});
        return false;
    }

    void check_motion_settle() {
        // Sharpen only the lossy video box once motion pauses so unchanged UI never flashes.
        const auto now = std::chrono::steady_clock::now();
        for (auto& [_, src] : sources_) {
            if (src.motion.needs_settle && !src.motion.settle_ready && now >= src.motion.settle_due) {
                src.motion.needs_settle = false;
                src.motion.streak = 0;
                if (src.window.active && !src.full && src.motion.lossy_bounds) {
                    src.motion.settle_ready = true;
                }
            }
        }
    }

    bool any_settle_pending() const noexcept {
        for (const auto& [_, src] : sources_) {
            if (src.motion.needs_settle || src.motion.settle_ready) return true;
        }
        return false;
    }

    bool reconcile() {
        for (auto it = sources_.begin(); it != sources_.end();) {
            if (observer_.registry().find_lifetime(it->first)) {
                ++it;
                continue;
            }
            auto& window = it->second.window;
            if (!reconcile_input(it->first) || !publish(Opcode::WindowDestroy, event_for(0, window))) return false;
            capture_.forget(it->first);
            it = sources_.erase(it);
        }
        auto records = observer_.registry().live_records();
        std::sort(records.begin(), records.end(), [](const auto& a, const auto& b) {
            return a.lifetime_id < b.lifetime_id;
        });
        unsigned count = 0;
        for (const auto& record : records) {
            const auto& observed = record.observation;
            const auto kind = role(record.role);
            const bool active = observed.mapped && (record.state == WindowState::Normal ||
                (kind >= 6 && record.state == WindowState::Discovered));
            auto found = sources_.find(record.lifetime_id);
            const bool fresh = found == sources_.end();
            if (fresh && (!kind || (!active && !record.counted))) continue;
            if (fresh && sources_.size() >= profile_.managed + profile_.ephemeral) return false;
            auto& source = sources_[record.lifetime_id];
            auto& window = source.window;
            const auto& bounds = observed.geometry;
            const bool changed = fresh || window.epoch != record.geometry_epoch || active != window.active;
            const auto owner = observer_.registry().find(observed.transient_for);
            auto parent = owner && owner->lifetime_id != record.lifetime_id && sources_.count(owner->lifetime_id)
                ? owner->lifetime_id : 0;
            for (auto ancestor = parent; ancestor; ) {
                const auto entry = sources_.find(ancestor);
                if (entry == sources_.end()) break;
                ancestor = entry->second.window.owner;
                if (ancestor == record.lifetime_id) { parent = 0; break; }
            }
            if (kind >= 6 && !parent) {
                std::uint64_t best_id = 0;
                std::int64_t best_dist = std::numeric_limits<std::int64_t>::max();
                for (auto it = sources_.rbegin(); it != sources_.rend(); ++it) {
                    const auto& w = it->second.window;
                    if (it->first == record.lifetime_id || !w.active || !w.counted) continue;
                    const std::int64_t cx = std::clamp<std::int64_t>(bounds.x, w.x, w.x + static_cast<int>(w.width));
                    const std::int64_t cy = std::clamp<std::int64_t>(bounds.y, w.y, w.y + static_cast<int>(w.height));
                    const std::int64_t dist = std::abs(bounds.x - cx) + std::abs(bounds.y - cy);
                    if (!best_id || dist < best_dist) {
                        best_id = it->first;
                        best_dist = dist;
                    }
                }
                parent = best_id;
            }
            const auto title = observed.title.size() <= 1024 && valid_wire_text(observed.title) ? observed.title : "";
            const bool meta = changed || parent != window.owner || window.title != title ||
                window.can_close != observed.supports_delete || window.modal != observed.modal;
            if (changed && !fresh) {
                if (!reconcile_input(record.lifetime_id)) return false;
                window.refresh = 0;
                if (record.geometry_epoch > window.epoch) {
                    auto invalid = event_for(0, window);
                    append(invalid, record.geometry_epoch);
                    append(invalid, static_cast<std::uint16_t>(active ? 1 : 2));
                    if (!publish(Opcode::SourceInvalidate, invalid)) return false;
                }
                capture_.forget(record.lifetime_id);
                source.full = true;
                source.presented = false;
                source.motion.needs_settle = false;
                source.motion.settle_ready = false;
                source.motion.lossy_bounds.reset();
                if (active) source.recovery.trigger(std::chrono::steady_clock::now());
            }
            window.id = record.lifetime_id;
            window.epoch = record.geometry_epoch;
            window.role = kind ? kind : window.role;
            window.owner = parent;
            window.title = title;
            window.modal = observed.modal;
            window.active = active;
            window.counted = record.counted;
            window.can_close = observed.supports_delete;
            window.x = bounds.x;
            window.y = bounds.y;
            window.width = bounds.width;
            window.height = bounds.height;
            if (meta && !publish(fresh ? Opcode::WindowCreate : Opcode::WindowMeta, window_created(window))) return false;
            if (active && changed && !publish(Opcode::WindowGeometry, window_geometry(window))) return false;
            if (meta) source.context = event_;
            if (record.counted) ++count;
        }
        if (count != managed_) {
            managed_ = count;
            CapturedWindow total;
            total.managed = count;
            if (!publish(Opcode::ManagedCount, window_count(total))) return false;
        }
        return true;
    }

    bool any_recovery_active() const noexcept {
        for (const auto& [_, src] : sources_) {
            if (src.recovery.active()) return true;
        }
        return false;
    }

    bool command(std::string_view packet) {
        Reader fields(packet);
        const auto opcode = static_cast<Opcode>(fields.u16());
        if (opcode == Opcode::QualityConfig) {
            if (const auto cfg = parse_quality_config(packet.substr(2))) quality_cfg_ = *cfg;
            return true;
        }
        if (opcode == Opcode::Settled) {
            const auto settled_source = fields.u64();
            const bool is_cursor = fields.u8() != 0;
            const bool accepted = fields.u8() != 0;
            if (!fields.done()) return false;
            if (total_in_flight_ > 0) --total_in_flight_;
            if (is_cursor) {
                cursor_pending_ = false;
                return cursor_state(accepted ? shape_ : 0);
            }
            const auto entry = sources_.find(settled_source);
            if (entry == sources_.end()) return true;
            auto& source = entry->second;
            const bool was_full = source.full_in_flight;
            if (source.in_flight > 0) --source.in_flight;
            if (!source.in_flight_large.empty()) {
                if (source.in_flight_large.front() && source.large_in_flight > 0) --source.large_in_flight;
                source.in_flight_large.pop_front();
            }
            if (source.in_flight == 0) {
                source.full_in_flight = false;
                source.large_in_flight = 0;
                source.in_flight_large.clear();
            }
            if (source.window.epoch != source.in_flight_epoch) return true;
            if (!accepted) {
                if (!source.recovery.record_failure(std::chrono::steady_clock::now())) return false;
                source.full = true;
            } else {
                source.presented = true;
                if (was_full) {
                    source.full_in_flight = false;
                    source.recovery.reset();
                }
            }
            return true;
        }
        const auto request = opcode == Opcode::ResyncRequired ? 0 : fields.u64();
        const auto id = fields.u64(), epoch = fields.u64();
        // id == 0 requests a full session window and frame resync after reconnect.
        if (opcode == Opcode::ResyncRequired && id == 0) {
            total_in_flight_ = 0;
            cursor_pending_ = false;
            cursor_dirty_ = true;
            for (auto& [_, src] : sources_) {
                src.in_flight = 0;
                src.full_in_flight = false;
                src.large_in_flight = 0;
                src.in_flight_large.clear();
                src.full = true;
                src.presented = false;
                src.motion.needs_settle = false;
                src.motion.settle_ready = false;
                src.motion.lossy_bounds.reset();
                src.recovery.trigger(std::chrono::steady_clock::now());
                if (!publish(Opcode::WindowCreate, window_created(src.window))) return false;
                if (src.window.active && !publish(Opcode::WindowGeometry, window_geometry(src.window))) return false;
                src.context = event_;
            }
            CapturedWindow total;
            total.managed = managed_;
            return publish(Opcode::ManagedCount, window_count(total));
        }
        const auto found = sources_.find(id);
        auto* source = found == sources_.end() ? nullptr : &found->second;
        const bool valid = source && source->window.epoch == epoch && source->window.active;
        if (opcode == Opcode::ResyncRequired) {
            if (valid && fields.u64() == source->window.generation && !source->full) {
                source->full = true;
                source->recovery.trigger(std::chrono::steady_clock::now());
            }
            return true;
        }
        if (opcode == Opcode::Input) {
            const auto context = fields.u64();
            // Same epoch pins window bounds so title or hover metadata updates never drop clicks.
            const auto target = valid && source->presented && context <= source->context
                ? observer_.registry().find_lifetime(id) : std::nullopt;
            unsigned outcome = 0;
            const auto result = observer_.checked_request(target ? target->observation.xid : 0, [&](Display*) {
                outcome = input_.apply(packet.substr(2), target ? &*target : nullptr);
            });
            if (result != X11Request::Complete) {
                if (result == X11Request::Disconnected) input_.mark_disconnected();
                if (!input_.release_all() || result != X11Request::Unavailable) return false;
                outcome = 3;
            }
            return outcome && reply(Opcode::InputResult, request, outcome, outcome == 2 ? 2 : 0);
        }
        const auto action = opcode == Opcode::WindowRequest ? fields.u8() : 0;
        const bool restore = action == 4 && source && source->window.counted &&
            source->window.epoch == epoch;
        if (!valid && !restore) return reply(Opcode::RequestState, request, 3, 2);
        bool ok = false;
        if (opcode == Opcode::RefreshRequest) {
            if (source->window.refresh) return reply(Opcode::RequestState, request, 3, 3);
            source->window.refresh = request;
            source->full = true;
            source->recovery.trigger(std::chrono::steady_clock::now());
            ok = true;
        } else if (opcode == Opcode::WindowRequest) {
            const auto width = fields.u32(), height = fields.u32();
            if (action == 1 && source->window.can_close) ok = observer_.request_close(id);
            if (action == 2) ok = observer_.request_resize(id, width, height);
            if ((action == 3 || action == 4) && source->window.counted) {
                const auto record = observer_.registry().find_lifetime(id);
                if (record) {
                    const auto xid = record->observation.xid;
                    const auto result = observer_.checked_request(xid, [&](Display* display) {
                        ok = action == 3 ? XIconifyWindow(display, xid, DefaultScreen(display))
                                         : XMapRaised(display, xid);
                    });
                    ok = ok && result == X11Request::Complete;
                }
            }
            if (action == 5) ok = observer_.request_focus(id);
        }
        return reply(Opcode::RequestState, request, ok ? 2 : 3, ok ? 0 : 4);
    }

    bool cursor_state(std::uint64_t shape) {
        std::string body;
        append(body, std::uint64_t{0});
        append(body, shape);
        append(body, std::uint64_t{0});
        append(body, std::uint8_t{1});
        return publish(Opcode::CursorState, body);
    }

    bool sample_cursor() {
        if (!managed_ || !cursor_dirty_) return true;
        cursor_dirty_ = false;
        auto cursor = std::unique_ptr<XFixesCursorImage, decltype(&XFree)>(
            XFixesGetCursorImage(observer_.display()), XFree);
        if (!cursor || cursor->cursor_serial == cursor_serial_) return true;
        cursor_serial_ = cursor->cursor_serial;
        if (!cursor->pixels || cursor->width > 256 || cursor->height > 256 || cursor->xhot >= cursor->width ||
            cursor->yhot >= cursor->height) return cursor_state(0);
        std::string header("XGCU");
        append(header, ++shape_);
        append(header, cursor->width);
        append(header, cursor->height);
        append(header, cursor->xhot);
        append(header, cursor->yhot);
        std::string pixels;
        const auto count = static_cast<unsigned>(cursor->width) * cursor->height;
        pixels.reserve(count * 4);
        for (unsigned i = 0; i < count; ++i) {
            const auto pixel = cursor->pixels[i];
            for (unsigned shift : {16, 8, 0, 24}) pixels.push_back(static_cast<char>(pixel >> shift));
        }
        cursor_pending_ = true;
        ++total_in_flight_;
        return send_frame_packet(header, pixels);
    }

    bool capture_next(bool& emitted) {
        emitted = false;
        const auto now = std::chrono::steady_clock::now();
        const auto slots = std::max<std::uint32_t>(1, profile_.slots);
        auto it = sources_.upper_bound(last_);
        for (auto remaining = sources_.size(); remaining; --remaining) {
            if (it == sources_.end()) it = sources_.begin();
            auto& source = (it++)->second;
            auto& window = source.window;
            if (!window.active) continue;
            if (source.recovery.exhausted(now)) return false;
            if (!source.recovery.ready(now)) continue;
            if (source.in_flight > 0) {
                const auto window_slots = std::min<std::uint32_t>(slots, max_window_small_in_flight);
                const bool can_pipeline = codecs_.allow_pipelined && source.presented &&
                    !source.full && !source.full_in_flight &&
                    source.large_in_flight < max_video_in_flight &&
                    source.in_flight < window_slots;
                if (!can_pipeline) continue;
            }
            if (source.full && capture_.track_damage(window.id, window.epoch) != CaptureStatus::Captured) continue;
            const bool doing_settle = !source.full && source.motion.settle_ready && source.motion.lossy_bounds;
            const bool video_motion_hint = !source.full && !doing_settle && codecs_.allow_jpeg &&
                quality_cfg_.mode != 1 && window.refresh == 0 &&
                ((quality_cfg_.mode == 2 && source.motion.streak >= 1U) || source.motion.streak >= 2U) &&
                source.motion.last_large != std::chrono::steady_clock::time_point{} &&
                (now - source.motion.last_large) <= 220ms;
            auto result = source.full ? capture_.capture(window.id, window.epoch)
                : doing_settle ? capture_.capture_region(window.id, window.epoch, *source.motion.lossy_bounds)
                : capture_.capture_changes(window.id, window.epoch,
                                           video_motion_hint ? CaptureHint::VideoMotion : CaptureHint::Exact);
            if (!result.image) {
                if (doing_settle) {
                    source.motion.settle_ready = false;
                    source.motion.lossy_bounds.reset();
                } else if (result.status != CaptureStatus::Unchanged &&
                           result.status != CaptureStatus::Busy) {
                    source.full = true;
                    source.recovery.trigger(now);
                }
                continue;
            }
            const auto record = observer_.registry().find_lifetime(window.id);
            if (!record || record->geometry_epoch != window.epoch) continue;
            const bool sent_full = source.full;
            if (sent_full) {
                ++window.generation;
                window.sequence = 0;
            } else ++window.sequence;

            const auto& raw_pixels = result.image->pixels();
            const bool raw_is_bgrx = result.image->is_raw_bgrx32();
            const std::size_t logical_raw_bytes = raw_is_bgrx ? (raw_pixels.size() / 4U) * 3U : raw_pixels.size();
            const std::string_view raw_view(reinterpret_cast<const char*>(raw_pixels.data()), raw_pixels.size());
            std::string converted_rgb24;
            MediaCodec chosen_codec = MediaCodec::Raw;
            std::optional<CompressedBlocks> encoded;
            std::vector<Rect> strip_regions;
            const bool any_codec = codecs_.allow_lz4 || codecs_.allow_zstd ||
                                   codecs_.allow_zstd_delta || codecs_.allow_jpeg;
            if (any_codec) {
                const std::size_t motion_min_bytes = (quality_cfg_.mode == 2) ? 32768U : large_frame_bytes;
                bool fast_motion = false;
                bool use_jpeg = false;
                if (!doing_settle && logical_raw_bytes >= motion_min_bytes) {
                    if (source.motion.last_large != std::chrono::steady_clock::time_point{} &&
                        (now - source.motion.last_large) <= 220ms) {
                        source.motion.streak = std::min(source.motion.streak + 1U, 100U);
                        fast_motion = true;
                    } else {
                        source.motion.streak = 1U;
                    }
                    source.motion.last_large = now;
                    if (codecs_.allow_jpeg && quality_cfg_.mode != 1 &&
                        result.image->format() == PixelFormat::Rgb24 && window.refresh == 0) {
                        use_jpeg = raw_is_bgrx ||
                                   (quality_cfg_.mode == 2 && source.motion.streak >= 1U) ||
                                   (quality_cfg_.mode == 0 && source.motion.streak >= 2U);
                    }
                }
                if (use_jpeg) {
                    // Keep video sharp (firm q>=78 floor) and rely on frame coalescing under congestion.
                    const int base_q = static_cast<int>(quality_cfg_.jpeg_quality);
                    const int eff_q = source.large_in_flight >= 2U ? std::max(78, base_q - 8)
                        : source.large_in_flight == 1U ? std::max(82, base_q - 4) : base_q;
                    const auto& img_regions = result.image->regions();
                    if (!sent_full && img_regions.size() == 1U) {
                        split_video_strips(img_regions.front(), strip_regions);
                    }
                    const auto& active_rects = strip_regions.empty() ? img_regions : strip_regions;
                    const std::uint32_t bpp = raw_is_bgrx ? 4U : 3U;
                    std::vector<JpegRect> rects;
                    rects.reserve(active_rects.size());
                    for (const auto& r : active_rects) {
                        rects.push_back({r.width, r.height, r.width * bpp});
                    }
                    encoded = raw_is_bgrx
                        ? jpeg_compress_bgrx32(raw_view, result.image->width(), result.image->height(),
                                               rects, eff_q, profile_.encoded, pool_)
                        : jpeg_compress_rgb24(raw_view, result.image->width(), result.image->height(),
                                              rects, eff_q, profile_.encoded, pool_);
                    if (encoded) {
                        chosen_codec = encoded->codec;
                        source.motion.needs_settle = true;
                        source.motion.settle_ready = false;
                        source.motion.settle_due = now + std::chrono::milliseconds(quality_cfg_.settle_ms);
                        const auto add_lossy = [&](const Rect& r) {
                            source.motion.lossy_bounds = source.motion.lossy_bounds
                                ? union_rect(*source.motion.lossy_bounds, r) : r;
                        };
                        if (sent_full) add_lossy({0, 0, result.image->width(), result.image->height()});
                        else for (const auto& r : img_regions) add_lossy(r);
                    } else {
                        strip_regions.clear();
                    }
                }
                if (!encoded) {
                    std::string_view lossless_view = raw_view;
                    if (raw_is_bgrx) {
                        converted_rgb24.resize(logical_raw_bytes);
                        const auto* s = raw_pixels.data();
                        auto* d = reinterpret_cast<std::uint8_t*>(converted_rgb24.data());
                        const std::size_t px_count = raw_pixels.size() / 4U;
                        for (std::size_t i = 0; i < px_count; ++i, s += 4, d += 3) {
                            d[0] = s[2];
                            d[1] = s[1];
                            d[2] = s[0];
                        }
                        lossless_view = converted_rgb24;
                    }
                    const unsigned ch = result.image->format() == PixelFormat::Rgb24 ? 3U : 4U;
                    encoded = compressor_.compress_auto(
                        lossless_view, profile_.encoded, pool_, codecs_.allow_lz4, codecs_.allow_zstd,
                        codecs_.allow_zstd_delta, ch, fast_motion);
                    if (encoded) chosen_codec = encoded->codec;
                    if (sent_full || doing_settle) {
                        source.motion.needs_settle = false;
                        source.motion.settle_ready = false;
                        source.motion.lossy_bounds.reset();
                    }
                }
            }

            const std::string_view send_view = encoded ? std::string_view(encoded->bytes)
                : (!converted_rgb24.empty() ? std::string_view(converted_rgb24) : raw_view);
            auto header = local_header(*record, *result.image, managed_,
                                       strip_regions.empty() ? nullptr : &strip_regions);
            append(header, window.generation);
            append(header, window.sequence);
            append(header, window.refresh);
            append(header, static_cast<std::uint8_t>(chosen_codec));
            append(header, static_cast<std::uint32_t>(send_view.size()));
            if (!send_frame_packet(header, send_view)) return false;
            last_ = window.id;
            const bool is_large = logical_raw_bytes >= large_frame_bytes;
            ++source.in_flight;
            ++total_in_flight_;
            source.in_flight_large.push_back(is_large);
            if (is_large) ++source.large_in_flight;
            source.in_flight_epoch = window.epoch;
            if (sent_full) source.full_in_flight = true;
            window.refresh = 0;
            source.full = false;
            emitted = true;
            break;
        }
        return true;
    }

    X11WindowObserver& observer_;
    FullCapture& capture_;
    ReservationPool pool_;
    BlockCompressor compressor_;
    DisplayInput input_;
    Profile profile_;
    HelperCodecs codecs_;
    ParsedQualityConfig quality_cfg_{0, 88, 200};
    std::map<std::uint64_t, Source> sources_;
    std::uint64_t event_ = 0, last_ = 0;
    unsigned total_in_flight_ = 0;
    unsigned managed_ = 0;
    std::uint64_t shape_ = 0;
    unsigned long cursor_serial_ = 0;
    bool cursor_dirty_ = true;
    bool cursor_pending_ = false, after_cursor_ = false;
};

Profile read_helper_profile() {
    Profile profile = goyshell_profile();
    const auto parse_env = [](const char* name, std::uint32_t& out) {
        const char* raw = std::getenv(name);
        if (!raw || !*raw) return;
        unsigned long parsed = std::strtoul(raw, nullptr, 10);
        if (parsed > 0 && parsed <= out) out = static_cast<std::uint32_t>(parsed);
    };
    parse_env("XGSHELL_LIMIT_AXIS", profile.axis);
    parse_env("XGSHELL_LIMIT_AREA", profile.area);
    parse_env("XGSHELL_LIMIT_ENCODED", profile.encoded);
    parse_env("XGSHELL_LIMIT_DECODED", profile.decoded);
    parse_env("XGSHELL_LIMIT_REGIONS", profile.regions);
    parse_env("XGSHELL_LIMIT_MANAGED", profile.managed);
    parse_env("XGSHELL_LIMIT_EPHEMERAL", profile.ephemeral);
    parse_env("XGSHELL_LIMIT_SLOTS", profile.slots);
    return valid_profile(profile) ? profile : reference_profile;
}

bool env_flag(const char* name) {
    const char* raw = std::getenv(name);
    return raw && std::strcmp(raw, "1") == 0;
}

}  // namespace

int run_capture_source() {
    const auto profile = read_helper_profile();
    HelperCodecs codecs{
        env_flag("XGSHELL_ALLOW_LZ4"),
        env_flag("XGSHELL_ALLOW_ZSTD"),
        env_flag("XGSHELL_ALLOW_ZSTD_DELTA"),
        env_flag("XGSHELL_ALLOW_PIPELINED"),
        env_flag("XGSHELL_ALLOW_JPEG") && jpeg_available(),
    };
    auto observer = X11WindowObserver::open(std::getenv("DISPLAY"));
    if (!observer) return 6;
    CaptureLimits limits;
    limits.axis = profile.axis;
    limits.area = profile.area;
    limits.image_bytes = std::min(profile.decoded, profile.encoded);
    limits.sources = profile.managed + profile.ephemeral;
    limits.max_regions = profile.regions;
    CaptureStatus status{};
    ReservationPool pool(capture_media_mib * 1024U * 1024U);
    auto capture = FullCapture::open(*observer, pool, status, limits);
    if (!capture) return 13;
    const auto result = DisplaySession(*observer, *capture, std::move(pool), profile, codecs).run();
    if (result == 11) notify(Opcode::Error, {});
    return result;
}

CaptureBridge::~CaptureBridge() { stop(); }

bool CaptureBridge::start(const SessionResources& resources, const protocol::Profile& profile,
                          bool allow_lz4, bool allow_zstd, bool allow_zstd_delta, bool allow_pipelined,
                          int quota_fd, bool allow_jpeg) {
    profile_ = valid_profile(profile) ? profile : reference_profile;
    allow_lz4_ = allow_lz4;
    allow_zstd_ = allow_zstd;
    allow_zstd_delta_ = allow_zstd_delta;
    allow_pipelined_ = allow_pipelined;
    allow_jpeg_ = allow_jpeg && protocol::jpeg_available();
    int fds[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds) != 0) return false;
    const int sock_buf = 1024 * 1024;
    for (int fd : fds) {
        (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sock_buf, sizeof(sock_buf));
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sock_buf, sizeof(sock_buf));
    }
    child_.kind = ProcessKind::Xvfb;
    child_.label = "capture helper";
    const ChildStreams streams{fds[1], fds[1], STDERR_FILENO};
    const bool started = spawn_child(child_, {"/proc/self/exe", "--capture-first-v1"},
        {{"DISPLAY", resources.display}, {"XAUTHORITY", resources.xauthority},
         {"XGSHELL_LIMIT_AXIS", std::to_string(profile_.axis)},
         {"XGSHELL_LIMIT_AREA", std::to_string(profile_.area)},
         {"XGSHELL_LIMIT_ENCODED", std::to_string(profile_.encoded)},
         {"XGSHELL_LIMIT_DECODED", std::to_string(profile_.decoded)},
         {"XGSHELL_LIMIT_REGIONS", std::to_string(profile_.regions)},
         {"XGSHELL_LIMIT_MANAGED", std::to_string(profile_.managed)},
         {"XGSHELL_LIMIT_EPHEMERAL", std::to_string(profile_.ephemeral)},
         {"XGSHELL_LIMIT_SLOTS", std::to_string(profile_.slots)},
         {"XGSHELL_ALLOW_LZ4", allow_lz4_ ? "1" : "0"},
         {"XGSHELL_ALLOW_ZSTD", allow_zstd_ ? "1" : "0"},
         {"XGSHELL_ALLOW_ZSTD_DELTA", allow_zstd_delta_ ? "1" : "0"},
         {"XGSHELL_ALLOW_PIPELINED", allow_pipelined_ ? "1" : "0"},
         {"XGSHELL_ALLOW_JPEG", allow_jpeg_ ? "1" : "0"}},
        -1, quota_fd, nullptr, &streams);
    ::close(fds[1]);
    if (started) pipe_ = fds[0];
    else ::close(fds[0]);
    return started;
}

void CaptureBridge::set_quality(const protocol::ParsedQualityConfig& cfg) {
    (void)command(Opcode::QualityConfig, payload_for(cfg));
}

bool CaptureBridge::trigger_full_resync() {
    std::string body;
    append(body, std::uint64_t{0});
    append(body, std::uint64_t{0});
    append(body, std::uint64_t{0});
    append(body, std::uint16_t{5});
    return command(Opcode::ResyncRequired, body);
}

bool CaptureBridge::command(Opcode opcode, std::string_view bytes) {
    std::string packet;
    append(packet, static_cast<std::uint16_t>(opcode));
    packet.append(bytes);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (commands_.size() >= 512) return false;
        commands_.push_back(std::move(packet));
    }
    cmd_wake_.notify();
    return true;
}

bool CaptureBridge::step() {
    if (pipe_ < 0) return false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        while (!commands_.empty()) {
            const auto& packet = commands_.front();
            const auto n = ::send(pipe_, packet.data(), packet.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
            if (n != static_cast<ssize_t>(packet.size())) return false;
            commands_.pop_front();
        }
        if (completed_.size() >= 128) return true;
    }
    // Packet boundaries keep lifecycle records distinct from compressed frame payloads.
    const std::uint64_t reserve_floor = std::min<std::uint64_t>(16U * 1024U * 1024U, pool_.capacity() / 4U);
    for (int turn = 0; turn < 512; ++turn) {
        if (!incoming_ && pool_.available() < reserve_floor) break;
        if (incoming_) {
            const std::size_t rem = incoming_->pixels.size() - received_;
            const auto n = ::recv(pipe_, incoming_->pixels.data() + received_, rem, MSG_DONTWAIT | MSG_TRUNC);
            if (n < 0) return errno == EINTR || errno == EAGAIN;
            if (!n || static_cast<std::size_t>(n) > rem) return false;
            received_ += static_cast<std::size_t>(n);
            if (received_ != incoming_->pixels.size()) continue;
        } else {
            char buffer[packet_size];
            const auto n = ::recv(pipe_, buffer, sizeof(buffer), MSG_DONTWAIT | MSG_TRUNC);
            if (n < 0) return errno == EINTR || errno == EAGAIN;
            if (!n || n > static_cast<ssize_t>(sizeof(buffer))) return false;
            std::string_view bytes(buffer, static_cast<std::size_t>(n));
            incoming_.emplace();
            if (bytes.substr(0, 4) == "XGC3" || bytes.substr(0, 4) == "XGCU") {
                std::string_view inline_payload;
                if (!parse_header(bytes, profile_, allow_lz4_, allow_zstd_, allow_zstd_delta_,
                                  allow_jpeg_, *incoming_, inline_payload)) return false;
                const auto size = static_cast<std::size_t>(incoming_->wire_bytes());
                incoming_->charge = pool_.reserve(std::max(size, std::string{}.capacity()));
                if (!incoming_->charge) return false;
                incoming_->pixels = make_exact_buffer(size);
                if (incoming_->pixels.capacity() > incoming_->charge.bytes()) {
                    incoming_->charge = pool_.reserve(incoming_->pixels.capacity());
                    if (!incoming_->charge) return false;
                }
                if (inline_payload.empty()) continue;
                std::memcpy(incoming_->pixels.data(), inline_payload.data(), inline_payload.size());
                received_ = inline_payload.size();
            } else {
                if (bytes.size() < 2) return false;
                Reader reader(bytes);
                incoming_->event = static_cast<Opcode>(reader.u16());
                if (incoming_->event == Opcode::Error) {
                    error_code_ = 11;
                    return false;
                }
                incoming_->payload = bytes.substr(2);
                if (incoming_->event == Opcode::ManagedCount) {
                    reader.u64();
                    managed_ = reader.u32();
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            completed_.push_back(std::move(*incoming_));
        }
        ready_wake_.notify();
        incoming_.reset();
        received_ = 0;
        if (completed_.size() >= 128) break;
    }
    return true;
}

bool CaptureBridge::stop() {
    cmd_wake_.notify();
    ready_wake_.notify();
    if (pipe_ >= 0) {
        ::close(pipe_);
        pipe_ = -1;
    }
    return child_.pid <= 0 || !stop_child(child_, 200, 400);
}

std::optional<CapturedWindow> CaptureBridge::take() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (completed_.empty()) return {};
    auto item = std::move(completed_.front());
    completed_.pop_front();
    return item;
}

std::string window_created(const CapturedWindow& window) {
    auto bytes = event_for(1, window);
    append(bytes, window.role);
    append(bytes, static_cast<std::uint8_t>(window.active ? 1 : window.counted ? 2 : 3));
    append(bytes, static_cast<std::uint16_t>((window.active ? 1 : 0) | (window.modal ? 2 : 0) |
        (window.counted ? 4 : 0) | (window.can_close ? 8 : 0)));
    append(bytes, window.owner);
    append(bytes, std::uint64_t{0});
    for (int i = 0; i < 5; ++i) append(bytes, std::uint32_t{0}); // Anchor and stack.
    append(bytes, std::uint8_t{0}); // Unknown grab.
    append(bytes, std::uint8_t{0});
    const std::string_view title = window.title.empty() ? std::string_view("XGshell remote window") : window.title;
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

std::string image_offer(const CapturedWindow& window, std::uint64_t transfer, std::uint64_t generation,
                       std::uint64_t sequence) {
    const bool has_regions = !window.regions.empty();
    std::string bytes;
    append(bytes, transfer);
    append(bytes, static_cast<std::uint8_t>(window.cursor ? MediaKind::Cursor
                                            : has_regions ? MediaKind::Region : MediaKind::Full));
    append(bytes, static_cast<std::uint8_t>(window.compressed_size ? window.codec : MediaCodec::Raw));
    append(bytes, std::uint16_t{0});
    const auto size = window.decoded_bytes();
    append(bytes, window.compressed_size ? window.compressed_size : size);
    append(bytes, size);
    append(bytes, window.id);
    if (window.cursor) {
        append(bytes, window.capture);
        append(bytes, window.width);
        append(bytes, window.height);
        append(bytes, window.stride);
        append(bytes, static_cast<std::uint16_t>(window.x));
        append(bytes, static_cast<std::uint16_t>(window.y));
        append(bytes, std::uint8_t{2});
        return bytes;
    }
    append(bytes, window.epoch);
    append(bytes, generation);
    append(bytes, sequence);
    append(bytes, window.capture);
    if (!has_regions) append(bytes, window.refresh);
    append(bytes, window.width);
    append(bytes, window.height);
    if (has_regions) {
        const std::uint32_t channels = window.format + 2U;
        append(bytes, window.format);
        append(bytes, static_cast<std::uint16_t>(window.regions.size()));
        for (const auto& rect : window.regions) {
            append(bytes, rect.x);
            append(bytes, rect.y);
            append(bytes, rect.width);
            append(bytes, rect.height);
            append(bytes, rect.width * channels);
        }
        return bytes;
    }
    append(bytes, window.stride);
    append(bytes, window.format);
    return bytes;
}

}  // namespace xgshell::server
