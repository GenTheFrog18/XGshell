#include "s01/local_worker.hpp"
#include "s01/host_quota.hpp"
#include "s01/transfer_deadline.hpp"
#include "s01/unique_fd.hpp"

#include "protocol/bytes.hpp"
#include "xgshell/protocol/lz4_blocks.hpp"
#include "xgshell/s04/presentation.hpp"

#include <QApplication>
#include <QMetaObject>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <poll.h>
#include <set>
#include <thread>
#include <utility>
#include <vector>

namespace xgshell::s01::local {
namespace {

using namespace protocol;
using S = SessionStats;
using namespace std::chrono_literals;

std::string make_exact_buffer(std::size_t n) {
    if (n <= 64) return std::string(n, '\0');
    std::string out;
    out.reserve(n);
    out.resize_and_overwrite(n, [](char*, std::size_t count) noexcept { return count; });
    return out;
}

// Single atomic decides GUI commit versus protocol revocation at the final boundary.
enum class Gate { Open, Revoked, Committed };
struct Job {
    Deadline offered = Clock::now(), admitted{}, first_chunk{}, assembled{};
    Deadline decode_start{}, decoded_at{}, commit_start{}, committed_at{}, refresh_start{};
    bool timed_out = false;
    s04::FullFrame frame;
    std::uint64_t transfer = 0;
    std::uint32_t length = 0;
    std::atomic<Gate> gate{Gate::Open};
    std::atomic<bool> decode_enqueued{false}, decode_done{false}, gui_done{false};
    bool decode_ok = false;
    bool inspected = false;
    bool prepared = false, accepted = false, first = false, invalidated = false;
    std::shared_ptr<const s04::FullPermit> permit;
    bool cursor = false;
    unsigned hot_x = 0, hot_y = 0;
    Reservation cursor_charge;
    Reservation loan;
    std::string bytes;
    std::string decoded;
    std::size_t read = 0;
    std::optional<TransferDeadline> deadline;
    MediaCodec codec = MediaCodec::Raw;
    std::uint32_t decoded_length = 0;
    std::uint32_t encoded_limit = reference_profile.encoded;
};

class GraphicalWorker final : public WorkerBackend {
public:
    GraphicalWorker(QApplication* app, std::unique_ptr<SshChannel> channel, const LaunchOptions& launch, Deadline start)
        : app_(app), pool_(local_media_mib * 1024U * 1024U), identity_(launch.id), start_(start),
          show_damage_(launch.show_damage),
          decoder_([this] { decoder_loop(); }),
          io_([this, link = std::move(channel), launch, start]() mutable {
              run(std::move(link), launch, start);
          }) {}
    ~GraphicalWorker() override {
        stop_reason_ = 2;
        io_wake_.notify();
        if (io_.joinable()) io_.join();
        {
            std::lock_guard<std::mutex> lock(decode_mutex_);
            decoder_stop_ = true;
        }
        decode_cv_.notify_all();
        if (decoder_.joinable()) decoder_.join();
        gui_.reset(); // Destroy widgets on the GUI thread while action queue still exists.
    }

    int wake_fd() const override { return ipc_wake_.fd(); }
    void drain_wake() override { ipc_wake_.drain(); }

    SessionStats statistics() override {
        SessionStats copy;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            copy = stats_;
        }
        copy[S::Reserved] = pool_.used();
        copy[S::Peak] = pool_.peak();
        return copy;
    }

    WorkerState advance(Deadline) override {
        std::lock_guard<std::mutex> lock(mutex_);
        auto snapshot = state_;
        state_.diagnostic.clear();
        return snapshot;
    }

    void service_gui() {
        std::vector<std::shared_ptr<Job>> active_jobs;
        std::deque<Notice> notices;
        std::deque<std::shared_ptr<const s04::FullPermit>> stale_permits;
        Profile profile{};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_jobs.reserve(jobs_.size());
            for (const auto& [_, job] : jobs_) active_jobs.push_back(job);
            notices.swap(notices_);
            stale_permits.swap(stale_permits_);
            profile = profile_;
        }
        if (!gui_ && !notices.empty()) {
            s04::PresentStatus status{};
            gui_ = s04::Presentation::open(identity_, profile, pool_, status, show_damage_);
            if (!gui_) {
                stop_reason_ = 4;
                io_wake_.notify();
                return;
            }
            gui_->on_action([this](s04::Action action) { enqueue(action); });
            gui_->on_close([this](auto id, auto epoch) { enqueue({id, epoch, 0, s04::ActionKind::Close}); });
        }
        if (gui_) {
            for (const auto& permit : stale_permits) gui_->cancel(permit);
        }
        for (const auto& item : notices) {
            const auto& surface = item.surface;
            if (item.type == Opcode::CursorState) gui_->show_cursor(surface.id, surface.counted);
            else if (item.type == Opcode::WindowCreate) {
                if (gui_->announce(surface) != s04::PresentStatus::Accepted) {
                    stop_reason_ = 4;
                    io_wake_.notify();
                }
            } else if (item.type == Opcode::WindowDestroy) gui_->destroy(surface.id);
            else if (item.type == Opcode::SourceInvalidate) {
                if (surface.active) gui_->update_surface(surface);
                else gui_->withdraw(surface.id, surface.epoch);
            } else if (item.type == Opcode::WindowMeta || item.type == Opcode::WindowGeometry) {
                gui_->update_surface(surface);
            } else if (item.type == Opcode::RequestState) {
                gui_->refresh_result(surface.id, false);
            }
        }
        if (!gui_) return;
        for (const auto& job : active_jobs) {
            if (!job->cursor && !job->inspected) prepare_widget(*job);
        }
        std::set<std::uint64_t> blocked_sources;
        for (const auto& job : active_jobs) {
            if (job->gui_done.load(std::memory_order_acquire)) continue;
            if (job->cursor) {
                commit_cursor(*job);
                continue;
            }
            if (job->gate.load(std::memory_order_acquire) == Gate::Revoked) {
                if (auto permit = copy_permit(*job)) gui_->cancel(permit);
                job->gui_done.store(true, std::memory_order_release);
                io_wake_.notify();
                continue;
            }
            if (blocked_sources.count(job->frame.id)) continue;
            if (job->decode_done.load(std::memory_order_acquire)) {
                commit_widget(*job);
            } else {
                blocked_sources.insert(job->frame.id);
            }
        }
    }

    void stop(unsigned reason, Deadline) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& [_, job] : jobs_) {
                auto expected = Gate::Open;
                job->gate.compare_exchange_strong(expected, Gate::Revoked);
            }
        }
        unsigned expected = 0;
        stop_reason_.compare_exchange_strong(expected, reason);
        io_wake_.notify();
        wake_gui();
    }

private:
    void wake_gui() {
        if (app_ && !gui_wake_pending_.exchange(true, std::memory_order_acq_rel)) {
            QMetaObject::invokeMethod(app_, [this] {
                gui_wake_pending_.store(false, std::memory_order_release);
                service_gui();
            }, Qt::QueuedConnection);
        }
    }

    std::shared_ptr<const s04::FullPermit> copy_permit(const Job& job) {
        std::lock_guard<std::mutex> lock(mutex_);
        return job.permit;
    }

    void decoder_loop() {
        for (;;) {
            std::shared_ptr<Job> job;
            {
                std::unique_lock<std::mutex> lock(decode_mutex_);
                decode_cv_.wait(lock, [&] { return decoder_stop_ || !decode_queue_.empty(); });
                if (decoder_stop_ && decode_queue_.empty()) return;
                job = std::move(decode_queue_.front());
                decode_queue_.pop_front();
            }
            if (job->gate.load(std::memory_order_acquire) == Gate::Open) {
                job->decode_start = Clock::now();
                job->decode_ok = decompressor_.decompress(job->bytes, job->decoded, job->codec, job->encoded_limit);
                job->decoded_at = Clock::now();
            }
            job->decode_done.store(true, std::memory_order_release);
            wake_gui();
            io_wake_.notify();
        }
    }

    void prepare_widget(Job& job) {
        job.inspected = true;
        s04::PreparedFull prepared{s04::PresentStatus::Stale, {}};
        if (job.gate.load(std::memory_order_acquire) == Gate::Open) {
            if (gui_->geometry(job.frame.id, job.frame.epoch, job.frame.width, job.frame.height) ==
                s04::PresentStatus::Accepted && (!job.frame.request ||
                gui_->expect_refresh(job.frame.id, job.frame.epoch, job.frame.request) == s04::PresentStatus::Accepted)) {
                prepared = gui_->prepare(job.frame);
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (job.gate.load(std::memory_order_acquire) == Gate::Revoked) {
                if (prepared.permit) gui_->cancel(prepared.permit);
                job.gui_done.store(true, std::memory_order_release);
            } else {
                job.permit = std::move(prepared.permit);
            }
            job.prepared = true;
        }
        io_wake_.notify();
    }

    void commit_cursor(Job& job) {
        if (job.gate.load(std::memory_order_acquire) == Gate::Revoked) {
            job.gui_done.store(true, std::memory_order_release);
            io_wake_.notify();
            return;
        }
        if (!job.decode_done.load(std::memory_order_acquire)) return;
        auto expected = Gate::Open;
        const std::string_view pixels = job.decoded_length ? std::string_view(job.decoded) : std::string_view(job.bytes);
        job.accepted = job.decode_ok && job.gate.compare_exchange_strong(expected, Gate::Committed) &&
            gui_->prepare_cursor(job.frame.id, job.frame.width, job.frame.height, job.hot_x, job.hot_y,
                                 pixels, job.cursor_charge);
        job.gui_done.store(true, std::memory_order_release);
        io_wake_.notify();
    }

    void commit_widget(Job& job) {
        auto permit = copy_permit(job);
        if (!job.decode_ok || !permit) {
            if (permit) gui_->cancel(permit);
            job.gui_done.store(true, std::memory_order_release);
            io_wake_.notify();
            return;
        }
        const std::string_view pixels = job.decoded_length ? std::string_view(job.decoded) : std::string_view(job.bytes);
        job.commit_start = Clock::now();
        const auto result = gui_->commit(permit, pixels, [&] {
            auto expected = Gate::Open;
            return job.gate.compare_exchange_strong(expected, Gate::Committed);
        });
        job.committed_at = Clock::now();
        job.accepted = result.status == s04::PresentStatus::Accepted;
        job.first = result.first.has_value();
        if (job.frame.request && job.accepted) gui_->refresh_result(job.frame.id, true);
        job.gui_done.store(true, std::memory_order_release);
        io_wake_.notify();
    }

    static s04::SurfaceRole surface_role(unsigned role) {
        if (role == 1) return s04::SurfaceRole::Normal;
        if (role == 2) return s04::SurfaceRole::Dialog;
        if (role == 6) return s04::SurfaceRole::Popup;
        if (role == 7) return s04::SurfaceRole::Tooltip;
        if (role == 8) return s04::SurfaceRole::Splash;
        return s04::SurfaceRole::Tool;
    }

    struct View {
        s04::Surface surface;
        unsigned width = 0, height = 0;
        bool awaiting = false;
        std::uint64_t refresh = 0;
        Deadline refresh_start{};
    };
    struct Notice {
        Opcode type;
        s04::Surface surface;
    };

    WireError notice(Opcode type, const s04::Surface& surface) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (notices_.size() >= 128) return WireError::TransferResource;
            notices_.push_back({type, surface});
        }
        wake_gui();
        return WireError::None;
    }

    void enqueue(s04::Action action) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!actions_.empty()) {
                auto& last = actions_.back();
                if (action.kind == s04::ActionKind::Motion && last.kind == action.kind &&
                    last.id == action.id && last.context == action.context) {
                    last = action;
                    io_wake_.notify();
                    return;
                }
                if (action.kind == s04::ActionKind::Scroll && last.kind == action.kind &&
                    last.id == action.id && last.epoch == action.epoch && last.context == action.context &&
                    last.space == action.space && last.mods == action.mods) {
                    constexpr std::int64_t limit = 16LL * 65536;
                    last.dx = static_cast<int>(std::clamp(static_cast<std::int64_t>(last.dx) + action.dx, -limit, limit));
                    last.dy = static_cast<int>(std::clamp(static_cast<std::int64_t>(last.dy) + action.dy, -limit, limit));
                    last.x = action.x;
                    last.y = action.y;
                    io_wake_.notify();
                    return;
                }
            }
            if (actions_.size() >= 128) {
                if (action.kind == s04::ActionKind::Motion) return;
                stop_reason_ = 4;
                io_wake_.notify();
                return;
            }
            actions_.push_back(action);
        }
        io_wake_.notify();
    }

    void send_action(SessionController& peer, Deadline now) {
        using Kind = s04::ActionKind;
        for (int batch = 0; batch < 4; ++batch) {
            if (!peer.started() || peer.stopping() || peer.outgoing().size() >= 4096 || pending_.size() >= 64) return;
            s04::Action action{};
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (actions_.empty()) return;
                action = actions_.front();
                actions_.pop_front();
            }
            const auto view = views_.find(action.id);
            const bool key = action.kind <= Kind::KeyUp;
            const bool up = action.kind == Kind::KeyUp || action.kind == Kind::ButtonUp;
            if (!up && action.kind != Kind::ReleaseAll &&
                (view == views_.end() || view->second.surface.epoch != action.epoch)) continue;
            const auto request = peer.next_request();
            std::string body;
            append(body, action.id);
            append(body, action.epoch);
            Opcode opcode = Opcode::Input;
            if (action.kind == Kind::Refresh) {
                if (view->second.refresh) continue;
                opcode = Opcode::RefreshRequest;
            } else if (action.kind >= Kind::Activate) {
                opcode = Opcode::WindowRequest;
                const auto& limits = peer.selection()->effective;
                if (action.kind == Kind::Resize && (action.x <= 0 || action.y <= 0 ||
                    static_cast<unsigned>(action.x) > limits.axis || static_cast<unsigned>(action.y) > limits.axis ||
                    static_cast<std::uint64_t>(action.x) * action.y > limits.area)) continue;
                append(body, static_cast<std::uint8_t>(action.kind == Kind::Close ? 1 : action.kind == Kind::Resize ? 2 :
                    action.kind == Kind::Minimize ? 3 : action.kind == Kind::Restore ? 4 : 5));
                append(body, static_cast<std::uint32_t>(action.x));
                append(body, static_cast<std::uint32_t>(action.y));
            } else {
                append(body, action.context);
                append(body, static_cast<std::uint8_t>(action.kind));
                append(body, static_cast<std::uint8_t>(action.space));
                append(body, static_cast<std::uint16_t>(action.mods));
                append(body, static_cast<std::uint32_t>(action.x));
                append(body, static_cast<std::uint32_t>(action.y));
                if (key || action.kind == Kind::ButtonDown || up) {
                    const auto device = std::make_pair(key, action.code);
                    if (up || action.kind == Kind::Repeat) {
                        auto press = held_.find(device);
                        if (press == held_.end()) continue;
                        append(body, press->second);
                        if (up) held_.erase(press);
                    } else {
                        if (!held_.emplace(device, request).second) continue;
                        append(body, request);
                    }
                    if (!key || !up) append(body, static_cast<std::uint16_t>(action.code));
                    if (key && !up) {
                        append(body, action.symbol);
                        append(body, std::uint32_t{1});
                        append(body, std::uint8_t{0});
                    }
                } else if (action.kind == Kind::Scroll) {
                    append(body, static_cast<std::uint32_t>(action.dx));
                    append(body, static_cast<std::uint32_t>(action.dy));
                } else if (action.kind == Kind::ReleaseAll) held_.clear();
            }
            if (pending_.size() >= 128 || !peer.request(opcode, body)) {
                peer.media_failure(11, now);
                return;
            }
            if (opcode == Opcode::RefreshRequest) {
                view->second.refresh = request;
                view->second.refresh_start = Clock::now();
                ++refreshes_;
                ++refresh_pending_;
            }
            pending_.emplace(request, action);
        }
    }

    void clear_refresh(View& view) {
        if (view.refresh) {
            view.refresh = 0;
            --refresh_pending_;
        }
    }

    void revoke_source_jobs(std::uint64_t source_id) {
        bool any = false;
        for (const auto& [_, job] : jobs_) {
            if (!job->cursor && job->frame.id == source_id) {
                job->invalidated = true;
                auto expected = Gate::Open;
                job->gate.compare_exchange_strong(expected, Gate::Revoked);
                any = true;
            }
        }
        if (any) wake_gui();
    }

    WireError window_fact(Opcode opcode, std::string_view payload, const Profile& limits) {
        Reader reader(payload);
        const auto event = reader.u64();
        if (event != last_event_ + 1) return WireError::InvalidState;
        last_event_ = event;
        if (opcode == Opcode::ManagedCount) return WireError::None;
        if (opcode == Opcode::CursorState) {
            const auto parsed = parse_cursor_state(payload);
            if (!parsed) return parsed.error();
            s04::Surface cursor;
            cursor.id = parsed->shape;
            cursor.counted = parsed->visible;
            return notice(opcode, cursor);
        }
        if (opcode == Opcode::WindowCreate || opcode == Opcode::WindowMeta) {
            const auto parsed = parse_window_meta(payload, limits);
            if (!parsed) return parsed.error();
            if (opcode == Opcode::WindowCreate) {
                if (views_.size() >= limits.managed + limits.ephemeral || parsed->id <= newest_) {
                    return WireError::InvalidState;
                }
                newest_ = parsed->id;
                auto& surface = views_[parsed->id].surface;
                surface.id = parsed->id;
                surface.epoch = parsed->epoch;
            }
            const auto found = views_.find(parsed->id);
            if (found == views_.end() || parsed->epoch != found->second.surface.epoch) {
                return WireError::InvalidState;
            }
            auto& view = found->second;
            auto& surface = view.surface;
            surface.context = event;
            surface.role = surface_role(parsed->role);
            surface.counted = (parsed->flags & 4) != 0;
            surface.modal = (parsed->flags & 2) != 0;
            surface.owner = parsed->owner;
            for (auto ancestor = surface.owner; ancestor;) {
                if (ancestor == parsed->id) return WireError::InvalidState;
                const auto parent = views_.find(ancestor);
                if (parent == views_.end()) return WireError::InvalidState;
                ancestor = parent->second.surface.owner;
            }
            surface.title = std::string(parsed->title);
            surface.active = parsed->state == 1;
            if (!surface.active) view.width = view.height = 0;
            return notice(opcode, surface);
        }
        if (opcode == Opcode::WindowGeometry) {
            const auto parsed = parse_window_geometry(payload, limits);
            if (!parsed) return parsed.error();
            const auto found = views_.find(parsed->id);
            if (found == views_.end() || parsed->epoch != found->second.surface.epoch || found->second.width) {
                return WireError::InvalidState;
            }
            auto& view = found->second;
            view.surface.context = event;
            view.surface.x = parsed->x;
            view.surface.y = parsed->y;
            view.width = parsed->width;
            view.height = parsed->height;
            return notice(opcode, view.surface);
        }
        if (opcode == Opcode::SourceInvalidate) {
            const auto parsed = parse_source_invalidate(payload);
            if (!parsed) return parsed.error();
            const auto found = views_.find(parsed->id);
            if (found == views_.end() || parsed->old_epoch != found->second.surface.epoch) {
                return WireError::InvalidState;
            }
            revoke_source_jobs(parsed->id);
            auto& view = found->second;
            view.surface.context = event;
            view.surface.epoch = parsed->new_epoch;
            view.surface.active = parsed->reason == 1;
            view.width = view.height = 0;
            clear_refresh(view);
            view.awaiting = true;
            return notice(opcode, view.surface);
        }
        const auto id = reader.u64(), epoch = reader.u64();
        const auto found = views_.find(id);
        if (found == views_.end() || epoch != found->second.surface.epoch) return WireError::InvalidState;
        auto& view = found->second;
        view.surface.context = event;
        revoke_source_jobs(id);
        const auto error = notice(opcode, view.surface);
        if (opcode == Opcode::WindowDestroy) {
            clear_refresh(view);
            views_.erase(found);
            for (auto& entry : views_) {
                if (entry.second.surface.owner == id) entry.second.surface.owner = 0;
            }
        }
        return error;
    }

    WireError on_frame(SessionController& peer, Opcode opcode, std::string_view payload) {
        switch (opcode) {
        case Opcode::Diagnostic:
            // Count only the validated warning category. Never retain text.
            if (Reader(payload).u8() == 2) ++warnings_;
            return WireError::None;
        case Opcode::InputResult: case Opcode::RequestState: {
            Reader reader(payload);
            const auto request = reader.u64();
            const auto result = reader.u8();
            const auto it = pending_.find(request);
            if (it == pending_.end()) return WireError::InvalidState;
            if ((opcode == Opcode::InputResult) != (it->second.kind <= s04::ActionKind::ReleaseAll))
                return WireError::InvalidState;
            if (opcode == Opcode::RequestState && result == 1) return WireError::None;
            auto view = views_.find(it->second.id);
            if (view != views_.end() && view->second.refresh == request && result >= 3) {
                clear_refresh(view->second);
                notice(Opcode::RequestState, view->second.surface);
            }
            pending_.erase(it);
            return WireError::None;
        }
        case Opcode::WindowMeta: case Opcode::CursorState:
        case Opcode::WindowCreate: case Opcode::WindowGeometry: case Opcode::WindowDestroy:
        case Opcode::SourceInvalidate: case Opcode::ManagedCount: {
            const auto& limits = peer.selection()->effective;
            if (!last_event_) {
                std::lock_guard<std::mutex> lock(mutex_);
                profile_ = limits;
            }
            if (opcode == Opcode::WindowDestroy && peer.transfers()) {
                Reader fields(payload);
                fields.u64();
                peer.transfers()->forget_source(fields.u64());
            }
            return window_fact(opcode, payload, limits);
        }
        case Opcode::Offer: {
            const auto& sel = *peer.selection();
            const auto parsed = parse_offer(payload, sel.effective, sel.enabled);
            if (!parsed) return parsed.error();
            const auto& offer = *parsed;
            const auto* info = peer.transfers()->descriptor(offer.id);
            if (!info || jobs_.count(offer.id) || jobs_.size() >= sel.effective.slots) return WireError::InvalidState;
            if (info->kind == MediaKind::Cursor) {
                auto job = std::make_shared<Job>();
                job->cursor = true;
                job->transfer = offer.id;
                job->length = offer.encoded;
                job->codec = offer.codec;
                job->decoded_length = offer.codec != MediaCodec::Raw ? offer.decoded : 0;
                job->encoded_limit = sel.effective.encoded;
                job->frame.id = offer.source;
                job->frame.width = offer.width;
                job->frame.height = offer.height;
                job->hot_x = offer.hot_x;
                job->hot_y = offer.hot_y;
                job->cursor_charge = pool_.reserve(3ULL * offer.decoded);
                job->prepared = true;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    jobs_.emplace(offer.id, std::move(job));
                }
                return WireError::None;
            }
            const auto found = views_.find(offer.source);
            if (found == views_.end()) return WireError::InvalidState;
            auto& view = found->second;
            if (offer.epoch != view.surface.epoch || (offer.request && view.refresh != offer.request) ||
                offer.width != view.width || offer.height != view.height || !view.width) return WireError::InvalidState;
            auto job = std::make_shared<Job>();
            job->transfer = offer.id;
            job->length = offer.encoded;
            job->codec = offer.codec;
            job->decoded_length = offer.codec != MediaCodec::Raw ? offer.decoded : 0;
            job->encoded_limit = sel.effective.encoded;
            if (offer.request) job->refresh_start = view.refresh_start;
            job->frame = {identity_, offer.source, offer.epoch, offer.generation, offer.sequence,
                          offer.capture, offer.request, offer.width, offer.height, offer.stride,
                          offer.format == 2 ? s04::FullFrame::Format::PremultipliedRgba32
                                            : s04::FullFrame::Format::Rgb24};
            if (!offer.regions.empty()) {
                job->frame.regions.reserve(offer.regions.size());
                for (const auto& r : offer.regions) {
                    job->frame.regions.push_back({r.x, r.y, r.width, r.height, r.stride});
                }
            }
            const bool fast_admitted = [&] {
                const auto p = peer.transfers()->progress(offer.id);
                return p && p->admitted;
            }();
            if (fast_admitted) {
                job->loan = peer.transfers()->hold_object(offer.id);
                job->bytes = make_exact_buffer(job->length);
                job->decoded = make_exact_buffer(job->decoded_length);
                const auto heap_capacity = [](const std::string& buffer) {
                    return buffer.capacity() > std::string{}.capacity() ? buffer.capacity() : 0;
                };
                if (!job->loan || heap_capacity(job->bytes) + heap_capacity(job->decoded) > job->loan.bytes()) {
                    return WireError::TransferResource;
                }
                job->admitted = Clock::now();
                if (peer.stopping() || view.awaiting) {
                    job->gate.store(Gate::Revoked, std::memory_order_release);
                }
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                jobs_.emplace(offer.id, std::move(job));
            }
            if (!fast_admitted) wake_gui();
            return WireError::None;
        }
        case Opcode::End: {
            const auto id = Reader(payload).u64();
            const auto it = jobs_.find(id);
            if (it == jobs_.end()) return WireError::InvalidState;
            auto& job = it->second;
            // End was validated by the ledger so assembly bytes are now immutable.
            job->assembled = Clock::now();
            if (!job->decoded_length) {
                job->decode_ok = true;
                job->decode_done.store(true, std::memory_order_release);
                wake_gui();
            } else if (job->decoded_length <= 65536) {
                // Decode tiny updates inline to skip a worker thread wakeup on typing and UI changes.
                if (job->gate.load(std::memory_order_acquire) == Gate::Open) {
                    job->decode_start = Clock::now();
                    job->decode_ok = io_decompressor_.decompress(
                        job->bytes, job->decoded, job->codec, job->encoded_limit);
                    job->decoded_at = Clock::now();
                }
                job->decode_done.store(true, std::memory_order_release);
                wake_gui();
            } else {
                job->decode_enqueued.store(true, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lock(decode_mutex_);
                    decode_queue_.push_back(job);
                }
                decode_cv_.notify_one();
            }
            return WireError::None;
        }
        case Opcode::Abort: {
            const auto id = Reader(payload).u64();
            const auto it = jobs_.find(id);
            if (it != jobs_.end()) {
                auto expected = Gate::Open;
                it->second->gate.compare_exchange_strong(expected, Gate::Revoked);
                wake_gui();
            }
            return WireError::None;
        }

        default: return WireError::None;
        }
    }

    void service_transfers(SessionController& peer, Deadline now) {
        if (jobs_.empty() || peer.ended()) return;
        std::vector<std::uint64_t> ids;
        ids.reserve(jobs_.size());
        for (const auto& [id, _] : jobs_) ids.push_back(id);
        for (const auto id : ids) {
            if (peer.ended()) return;
            const auto it = jobs_.find(id);
            if (it == jobs_.end()) continue;
            service_single_transfer(peer, *it->second, now);
        }
    }

    void service_single_transfer(SessionController& peer, Job& job, Deadline now) {
        auto* ledger = peer.transfers();
        const auto progress = ledger->progress(job.transfer);
        if (!progress) return;
        if (!job.deadline) job.deadline.emplace(now);
        const auto limit = job.deadline->observe(*progress, now);
        if (limit != MediaDeadline::Live && !job.timed_out) {
            job.timed_out = true;
            ++timeouts_;
        }
        if (limit == MediaDeadline::Timeout || limit == MediaDeadline::Settlement) {
            peer.media_failure(limit == MediaDeadline::Timeout ? 9 : 10, now);
            return;
        }
        const bool stop = peer.stopping() || job.invalidated || limit == MediaDeadline::Cancel;
        if (stop) {
            auto expected = Gate::Open;
            if (job.gate.compare_exchange_strong(expected, Gate::Revoked)) wake_gui();
        }
        if (!progress->admitted) {
            const bool lost_dependency = (!views_.count(job.frame.id) || views_.at(job.frame.id).awaiting) && !job.frame.regions.empty();
            bool prepared = false;
            bool reserved = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                prepared = job.prepared;
                reserved = job.cursor ? static_cast<bool>(job.cursor_charge) : static_cast<bool>(job.permit);
            }
            if (!prepared && !stop && !lost_dependency) return;
            if (stop || lost_dependency || !reserved || ledger->reserve_receive(job.transfer, 0, [](const MediaOffer&) {
                    return true; // The GUI already checked this exact offer's identity and geometry.
                }) != WireError::None) {
                peer.media_control({Opcode::Reject, job.transfer, 0,
                                    stop ? MediaReason::Canceled : job.frame.regions.empty() ? MediaReason::Resource
                                                                                           : MediaReason::Dependency}, now);
                job.gate.store(Gate::Revoked, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (job.permit) stale_permits_.push_back(std::exchange(job.permit, {}));
                }
                wake_gui();
                finish_transfer(peer, job, false, now, S::Rejected);
                return;
            }
            job.loan = ledger->hold_object(job.transfer);
            // Construct at exact size so small compressed regions do not overallocate capacity.
            job.bytes = make_exact_buffer(job.length);
            job.decoded = make_exact_buffer(job.decoded_length);
            const auto heap_capacity = [](const std::string& buffer) {
                return buffer.capacity() > std::string{}.capacity() ? buffer.capacity() : 0;
            };
            if (heap_capacity(job.bytes) + heap_capacity(job.decoded) > job.loan.bytes()) {
                peer.media_failure(10, now);
                return;
            }
            if (peer.media_control({Opcode::Admit, job.transfer}, now)) job.admitted = Clock::now();
            return;
        }
        if (stop && !progress->canceled && job.gate.load(std::memory_order_acquire) == Gate::Revoked && !progress->barrier) {
            if (!peer.media_control({Opcode::Cancel, job.transfer, 0, MediaReason::Canceled}, now)) return;
        }
        if (progress->complete > progress->credited) {
            if (!peer.media_control({Opcode::CreditReturn, job.transfer, progress->complete}, now)) return;
        }
        const bool decode_ready = !job.decode_enqueued.load(std::memory_order_acquire) ||
            job.decode_done.load(std::memory_order_acquire);
        if (!progress->barrier || !job.gui_done.load(std::memory_order_acquire) || !decode_ready) return;
        const auto permit = copy_permit(job);
        const bool accepted = !progress->canceled && job.accepted &&
            (job.cursor || static_cast<bool>(permit)) &&
            ledger->present(job.transfer, job.cursor ? job.cursor_charge : permit->reservation(),
                            [](const MediaOffer&) { return true; }) == WireError::None;
        std::string{}.swap(job.bytes);
        std::string{}.swap(job.decoded);
        job.loan = {};
        if (ledger->release_object(job.transfer) != WireError::None) {
            peer.media_failure(10, now);
            return;
        }
        const auto outcome = progress->canceled ? MediaOutcome::Canceled
            : accepted ? MediaOutcome::Accepted : MediaOutcome::Rejected;
        const auto reason = progress->canceled ? MediaReason::Canceled : accepted ? MediaReason::None : MediaReason::Decode;
        const bool settled = peer.media_control({Opcode::Settled, job.transfer, progress->complete, reason, outcome}, now);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            job.permit.reset(); // Persistent Qt backing keeps its own copy of the charge.
        }
        if (settled && accepted && job.first) peer.first_content_accepted(now);
        finish_transfer(peer, job, accepted, now, progress->canceled ? S::Canceled : S::Discarded);
    }

    void finish_transfer(SessionController& peer, const Job& job, bool accepted, Deadline now, S::Field unsuccessful) {
        const bool region = !job.frame.regions.empty();
        auto found = views_.find(job.frame.id);
        if (!job.cursor && found != views_.end() && !job.invalidated) {
            if (!region && accepted) found->second.awaiting = false;
            if (job.frame.request) {
                clear_refresh(found->second);
                if (!accepted) notice(Opcode::RequestState, found->second.surface);
            }
        }
        if (region && !accepted && found != views_.end() && !found->second.awaiting && !peer.stopping() && !peer.ended() && !job.invalidated) {
            found->second.awaiting = true;
            std::string request;
            append(request, job.frame.id);
            append(request, job.frame.epoch);
            append(request, job.frame.generation);
            append(request, std::uint16_t{3}); // Lost update dependency.
            peer.publish(Opcode::ResyncRequired, request, now);
        }
        const auto transfer_id = job.transfer;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!job.cursor) {
            if (job.admitted != Deadline{}) stats_.times[S::Admission].add(job.admitted - job.offered);
            if (job.assembled != Deadline{} && job.first_chunk != Deadline{})
                stats_.times[S::Assembly].add(job.assembled - job.first_chunk);
            if (!accepted) {
                ++stats_[unsuccessful];
            } else {
                ++stats_[region ? S::Region : S::Full];
                stats_[S::Raw] += job.decoded_length ? job.decoded_length : job.length;
                stats_[S::Encoded] += job.length;
                if (job.decoded_length) {
                    stats_[S::Lz4Raw] += job.decoded_length;
                    stats_[S::Lz4Encoded] += job.length;
                    stats_.times[S::Decode].add(job.decoded_at - job.decode_start);
                }
                stats_.times[S::Commit].add(job.committed_at - job.commit_start);
                if (job.first) {
                    stats_[S::FirstCommit] = std::chrono::duration_cast<std::chrono::microseconds>(
                        job.committed_at - start_).count();
                }
                if (job.frame.request) stats_.times[S::Refresh].add(job.committed_at - job.refresh_start);
            }
        }
        jobs_.erase(transfer_id);
    }

    void snapshot(SshChannel& channel, SessionController& peer, bool debug) {
        WorkerState state;
        state.stage = peer.stopping() ? 7 : peer.started() ? 6 : std::max(1U, peer.stage());
        state.accepted_content = peer.started();
        state.ended = peer.ended();
        state.stopping = peer.stopping();
        state.stop_request = peer.stop_request();
        if (peer.exit()) state.exit = *peer.exit();
        if (state.ended && peer.failure() != SessionFailure::None) {
            state.exit.kind = RemoteExitKind::Failure;
            state.exit.result = 0;
        }
        if (state.ended && peer.local_cleanup_complete() != true) state.exit.cleanup_complete = false;
        if (peer.peer_error()) {
            state.error = peer.peer_error()->code;
            state.detail = "remote session reported a failure";
        } else if (peer.failure() == SessionFailure::FirstContentTimeout) {
            state.error = 9;
            state.detail = "timed out waiting for the first locally accepted image";
        } else if (peer.exit() && !peer.started()) {
            state.detail = "remote application exited before locally accepted content";
        } else if (peer.failure() == SessionFailure::Transport) {
            state.error = 8;
            state.detail = "SSH stream closed; check destination, host trust and authentication";
        }
        if (debug) state.diagnostic = channel.take_diagnostics();
        bool notify_ipc = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto now = Clock::now();
            const auto us = [](Clock::duration d) {
                return std::chrono::duration_cast<std::chrono::microseconds>(d).count();
            };
            stats_[S::Uptime] = us(now - start_);
            stats_[S::Stopping] = state.stopping;
            stats_[S::Failure] = static_cast<unsigned>(peer.failure());
            const auto& traffic = peer.traffic();
            stats_[S::Received] = traffic.received;
            stats_[S::Sent] = traffic.sent;
            stats_[S::Heartbeats] = traffic.challenges;
            stats_[S::HeartbeatTimeouts] = traffic.timeouts;
            if (traffic.replies > stats_.times[S::Heartbeat].total)
                stats_.times[S::Heartbeat].add(traffic.last_round_trip);
            stats_[S::Refreshes] = refreshes_;
            stats_[S::RefreshPending] = refresh_pending_;
            stats_[S::Warnings] = warnings_;
            stats_[S::RemoteError] = peer.peer_error() ? peer.peer_error()->code : 0;
            stats_[S::TransferTimeouts] = timeouts_;
            stats_[S::Pending] = !jobs_.empty();
            std::uint64_t pending_bytes = 0;
            std::uint64_t oldest_age = 0;
            for (const auto& [_, job] : jobs_) {
                pending_bytes += job->length;
                oldest_age = std::max<std::uint64_t>(oldest_age, static_cast<std::uint64_t>(us(now - job->offered)));
            }
            stats_[S::PendingBytes] = pending_bytes;
            stats_[S::PendingAge] = oldest_age;
            if (auto* ledger = peer.transfers()) {
                stats_[S::Available] = ledger->available();
                stats_[S::Outstanding] = peer.selection()->effective.credit - ledger->available();
            }
            notify_ipc = state.ended || !state.diagnostic.empty() || state.stage != state_.stage ||
                state.accepted_content != state_.accepted_content || state.stopping != state_.stopping ||
                state.error != state_.error || state.stop_request != state_.stop_request;
            state_ = std::move(state);
        }
        if (notify_ipc) ipc_wake_.notify();
    }

    void run(std::unique_ptr<SshChannel> channel, const LaunchOptions& launch, Deadline start) {
        try {
            Hello capabilities;
            capabilities.ceiling = goyshell_profile();
            capabilities.supported |= pipelined_regions_capability | fast_small_push_capability;
            if (lz4_available()) capabilities.supported |= lz4_capability;
            if (zstd_available()) capabilities.supported |= zstd_capability | zstd_delta_capability;
            SessionController peer(Role::Client, start, launch.timing, launch.request, capabilities);
            FrameSink sink;
            sink.frame = [&](const Header& header, std::string_view body) {
                return on_frame(peer, header.opcode, body);
            };
            sink.begin_chunk = [&](const ChunkPrefix& chunk) {
                const auto it = jobs_.find(chunk.transfer);
                if (it == jobs_.end()) return WireError::TransferState;
                auto& job = *it->second;
                if (chunk.offset != job.read || chunk.bytes > job.bytes.size() - job.read) {
                    return WireError::TransferState;
                }
                active_chunk_transfer_ = chunk.transfer;
                return WireError::None;
            };
            sink.chunk_data = [&](std::string_view data, bool) {
                const auto it = jobs_.find(active_chunk_transfer_);
                if (it == jobs_.end()) return WireError::TransferState;
                auto& job = *it->second;
                if (data.size() > job.bytes.size() - job.read) return WireError::TransferState;
                if (!job.read) job.first_chunk = Clock::now();
                std::memcpy(job.bytes.data() + job.read, data.data(), data.size());
                job.read += data.size();
                return WireError::None;
            };
            peer.enable_media(pool_, std::move(sink));
            do {
                const auto now = Clock::now();
                if (const auto stop = stop_reason_.load()) peer.request_stop(stop, now);
                send_action(peer, now);
                advance_client(*channel, peer, now);
                service_transfers(peer, now);
                if (!peer.ended() && !peer.outgoing().empty()) advance_client(*channel, peer, Clock::now());
                // Reap SSH before publishing terminal status when a transfer deadline ends the session.
                if (peer.ended() && !peer.local_cleanup_complete().has_value()) {
                    advance_client(*channel, peer, Clock::now());
                }
                snapshot(*channel, peer, launch.request.debug);
                if (!peer.ended()) {
                    bool has_actions = false;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        has_actions = !actions_.empty();
                    }
                    const int timeout_ms = (has_actions && peer.started() && !peer.stopping() && peer.outgoing().empty()) ? 0 : 20;
                    pollfd fds[] = {
                        {channel->protocol_fd(), static_cast<short>(POLLIN | (!peer.outgoing().empty() ? POLLOUT : 0)), 0},
                        {channel->diagnostics_fd(), POLLIN, 0},
                        {io_wake_.fd(), POLLIN, 0},
                    };
                    const int ready = ::poll(fds, 3, timeout_ms);
                    if (ready > 0 && (fds[2].revents & POLLIN)) io_wake_.drain();
                }
            } while (!peer.ended());
        } catch (...) {
            channel->stop();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                state_.ended = true;
            }
            ipc_wake_.notify();
        }
    }

    QApplication* app_ = nullptr;
    std::atomic<bool> gui_wake_pending_{false};
    EventFd io_wake_;
    EventFd ipc_wake_;
    ReservationPool pool_;
    s04::SessionIdentity identity_;
    const Deadline start_;
    const bool show_damage_;
    SessionStats stats_;
    std::uint64_t refreshes_ = 0, refresh_pending_ = 0, timeouts_ = 0, warnings_ = 0;
    std::mutex mutex_;
    std::map<std::uint64_t, std::shared_ptr<Job>> jobs_;
    WorkerState state_;
    std::atomic<unsigned> stop_reason_{0};
    std::unique_ptr<s04::Presentation> gui_;
    BlockDecompressor decompressor_;
    BlockDecompressor io_decompressor_;
    std::mutex decode_mutex_;
    std::condition_variable decode_cv_;
    std::deque<std::shared_ptr<Job>> decode_queue_;
    bool decoder_stop_ = false;
    std::deque<s04::Action> actions_;
    std::deque<Notice> notices_;
    std::deque<std::shared_ptr<const s04::FullPermit>> stale_permits_;
    std::map<std::pair<bool, unsigned>, std::uint64_t> held_;
    std::map<std::uint64_t, s04::Action> pending_;
    std::map<std::uint64_t, View> views_;
    Profile profile_{};
    std::uint64_t last_event_ = 0, newest_ = 0;
    std::uint64_t active_chunk_transfer_ = 0;
    std::thread decoder_;
    std::thread io_;
};

}  // namespace

int run_graphical_worker(Connection launcher, const LaunchOptions& launch,
                         std::unique_ptr<SshChannel> channel, Deadline start) {
    int argc = 1;
    char client[] = "xgshell";
    char* argv[] = {client, nullptr};
    qputenv("QT_QPA_PLATFORM", "xcb");
    QApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    GraphicalWorker backend(&app, std::move(channel), launch, start);
    std::atomic<bool> finished{false};
    int result = 1;
    // Separate GUI, IPC, and protocol loops so a slow paint cannot delay SSH cleanup.
    std::thread ipc([&] {
        try {
            result = serve_worker(std::move(launcher), launch, backend);
        } catch (...) {
            backend.stop(4, Clock::now());
        }
        finished = true;
        QMetaObject::invokeMethod(&app, "quit", Qt::QueuedConnection);
    });
    QTimer::singleShot(0, &app, [&] {
        if (finished) app.quit();
        else backend.service_gui();
    });
    try {
        app.exec();
    } catch (...) {
        backend.stop(4, Clock::now());
    }
    ipc.join();
    return result;
}

}  // namespace xgshell::s01::local
