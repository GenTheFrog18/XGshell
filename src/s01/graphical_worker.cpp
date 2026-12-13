#include "s01/local_worker.hpp"
#include "s01/host_quota.hpp"
#include "s01/transfer_deadline.hpp"

#include "protocol/bytes.hpp"
#include "xgshell/protocol/lz4_blocks.hpp"
#include "xgshell/s04/presentation.hpp"

#include <QApplication>

#include <atomic>
#include <cstring>
#include <mutex>
#include <map>
#include <thread>
#include <utility>

namespace xgshell::s01::local {
namespace {

using namespace protocol;
using S = SessionStats;
using namespace std::chrono_literals;

// The protocol thread owns the ledger and assembly writes. The GUI thread
// only reads complete bytes. A single atomic decides commit versus revocation
// at the final GUI boundary, after the copy and before widget state changes.
enum class Gate { Open, Revoked, Committed };
struct Job {
    // The I/O owner publishes assembly times before ready. The GUI
    // publishes decode and commit times before gui_done.
    Deadline offered = Clock::now(), admitted{}, first_chunk{}, assembled{};
    Deadline decoded_at{}, decode_start{}, committed_at{}, refresh_start{};
    bool timed_out = false;
    s04::FullFrame frame;
    std::uint64_t transfer = 0;
    std::uint32_t length = 0;
    std::atomic<Gate> gate{Gate::Open};
    std::atomic<bool> ready{false}, gui_done{false};
    bool inspected = false;
    bool prepared = false, accepted = false, first = false;
    std::shared_ptr<const s04::FullPermit> permit;
    bool cursor = false;
    unsigned hot_x = 0, hot_y = 0;
    Reservation cursor_charge;
    Reservation loan;
    std::string bytes;
    std::string decoded;
    std::uint32_t decoded_length = 0; // Zero for raw media.

    std::optional<std::string_view> pixels() {
        if (!decoded_length) return bytes;
        if (!decompress_blocks(bytes, decoded)) return {};
        return decoded;
    }
};

class GraphicalWorker final : public WorkerBackend {
public:
    GraphicalWorker(std::unique_ptr<SshChannel> channel, const LaunchOptions& launch, Deadline start)
        : pool_(local_media_mib * 1024U * 1024U), identity_(launch.id), start_(start),
          show_damage_(launch.show_damage),
          io_([this, link = std::move(channel), launch, start]() mutable {
              run(std::move(link), launch, start);
          }) {}
    ~GraphicalWorker() override {
        stop_reason_ = 2;
        io_.join();
        gui_.reset(); // Destroy widgets while their action queue still exists.
    }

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
        std::shared_ptr<Job> job;
        std::deque<Notice> notices;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            job = job_;
            notices.swap(notices_);
        }
        if (!gui_ && !notices.empty()) {
            s04::PresentStatus status{};
            gui_ = s04::Presentation::open(identity_, profile_, pool_, status, show_damage_);
            if (!gui_) {
                stop_reason_ = 4;
                return;
            }
            gui_->on_action([this](s04::Action action) { enqueue(action); });
            gui_->on_close([this](auto id, auto epoch) { enqueue({id, epoch, 0, s04::ActionKind::Close}); });
        }
        for (const auto& item : notices) {
            const auto& surface = item.surface;
            if (item.type == Opcode::CursorState) gui_->show_cursor(surface.id, surface.counted);
            else if (item.type == Opcode::WindowCreate) {
                if (gui_->announce(surface) != s04::PresentStatus::Accepted) stop_reason_ = 4;
            } else if (item.type == Opcode::WindowDestroy) gui_->destroy(surface.id);
            else if (item.type == Opcode::SourceInvalidate) {
                if (surface.active) gui_->update_surface(surface);
                else gui_->withdraw(surface.id, surface.epoch);
            }
            else if (item.type == Opcode::WindowMeta || item.type == Opcode::WindowGeometry) gui_->update_surface(surface);
            else if (item.type == Opcode::RequestState) gui_->refresh_result(surface.id, false);
        }
        if (job && gui_) service_widget(*job);
        QApplication::processEvents(QEventLoop::AllEvents, 2);
    }
    void stop(unsigned reason, Deadline) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (job_) {
            auto expected = Gate::Open;
            job_->gate.compare_exchange_strong(expected, Gate::Revoked);
        }
        unsigned expected = 0;
        stop_reason_.compare_exchange_strong(expected, reason);
    }

private:
    void service_widget(Job& job) {
        if (job.cursor) {
            if (job.gui_done) return;
            if (job.gate == Gate::Revoked) job.gui_done = true;
            else if (job.ready) {
                auto expected = Gate::Open;
                const auto pixels = job.pixels();
                job.accepted = pixels && job.gate.compare_exchange_strong(expected, Gate::Committed) &&
                    gui_->prepare_cursor(job.frame.id, job.frame.width, job.frame.height, job.hot_x, job.hot_y,
                                         *pixels, job.cursor_charge);
                job.gui_done = true;
            }
            return;
        }
        if (!job.inspected) {
            job.inspected = true;
            s04::PreparedFull prepared{s04::PresentStatus::Stale, {}};
            if (job.gate == Gate::Open) {
                if (gui_->geometry(job.frame.id, job.frame.epoch, job.frame.width, job.frame.height) ==
                    s04::PresentStatus::Accepted && (!job.frame.request ||
                    gui_->expect_refresh(job.frame.id, job.frame.epoch, job.frame.request) == s04::PresentStatus::Accepted)) {
                    prepared = gui_->prepare(job.frame);
                }
            }
            std::lock_guard<std::mutex> lock(mutex_);
            job.permit = std::move(prepared.permit);
            job.prepared = true;
        }
        if (job.gui_done) return;
        if (job.gate == Gate::Revoked) {
            if (gui_ && job.permit) gui_->cancel(job.permit);
            job.gui_done = true;
        } else if (job.ready) {
            job.decode_start = Clock::now();
            const auto pixels = job.pixels();
            job.decoded_at = Clock::now();
            if (!pixels) {
                gui_->cancel(job.permit);
                job.gui_done = true;
                return;
            }
            const auto result = gui_->commit(job.permit, *pixels, [&] {
                auto expected = Gate::Open;
                return job.gate.compare_exchange_strong(expected, Gate::Committed);
            });
            job.committed_at = Clock::now();
            job.accepted = result.status == s04::PresentStatus::Accepted;
            job.first = result.first.has_value();
            if (job.frame.request && job.accepted) gui_->refresh_result(job.frame.id, true);
            job.gui_done = true;
        }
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
        std::lock_guard<std::mutex> lock(mutex_);
        if (notices_.size() >= 128) return WireError::TransferResource;
        notices_.push_back({type, surface});
        return WireError::None;
    }

    void enqueue(s04::Action action) {
        std::lock_guard<std::mutex> lock(mutex_);
        // Only unpublished consecutive motion may be coalesced.
        if (!actions_.empty() && action.kind == s04::ActionKind::Motion) {
            auto& last = actions_.back();
            if (last.kind == action.kind && last.id == action.id && last.context == action.context) {
                last = action;
                return;
            }
        }
        if (actions_.size() >= 128) {
            stop_reason_ = 4;
            return;
        }
        actions_.push_back(action);
    }

    void send_action(SessionController& peer, Deadline now) {
        using Kind = s04::ActionKind;
        if (!peer.started() || peer.stopping() || !peer.outgoing().empty()) return;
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
            (view == views_.end() || view->second.surface.epoch != action.epoch)) return;
        const auto request = peer.next_request();
        std::string body;
        append(body, action.id);
        append(body, action.epoch);
        Opcode opcode = Opcode::Input;
        if (action.kind == Kind::Refresh) {
            if (view->second.refresh) return;
            opcode = Opcode::RefreshRequest;
        } else if (action.kind >= Kind::Activate) {
            opcode = Opcode::WindowRequest;
            const auto& limits = peer.selection()->effective;
            if (action.kind == Kind::Resize && (action.x <= 0 || action.y <= 0 ||
                static_cast<unsigned>(action.x) > limits.axis || static_cast<unsigned>(action.y) > limits.axis ||
                static_cast<std::uint64_t>(action.x) * action.y > limits.area)) return;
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
                    if (press == held_.end()) return;
                    append(body, press->second);
                    if (up) held_.erase(press);
                } else {
                    if (!held_.emplace(device, request).second) return;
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

    void clear_refresh(View& view) {
        if (view.refresh) {
            view.refresh = 0;
            --refresh_pending_;
        }
    }

    WireError window_fact(Opcode opcode, std::string_view payload) {
        Reader reader(payload);
        const auto event = reader.u64();
        if (event != last_event_ + 1) return WireError::InvalidState;
        last_event_ = event;
        if (opcode == Opcode::ManagedCount) return WireError::None;
        if (opcode == Opcode::CursorState) {
            s04::Surface cursor;
            cursor.id = reader.u64();
            reader.u64();
            cursor.counted = reader.u8();
            return notice(opcode, cursor);
        }
        const auto id = reader.u64(), epoch = reader.u64();
        if (opcode == Opcode::WindowCreate) {
            if (views_.size() >= 32 || id <= newest_) return WireError::InvalidState;
            newest_ = id;
            auto& surface = views_[id].surface;
            surface.id = id;
            surface.epoch = epoch;
        }
        const auto found = views_.find(id);
        if (found == views_.end() || epoch != found->second.surface.epoch) return WireError::InvalidState;
        auto& view = found->second;
        auto& surface = view.surface;
        surface.context = event;
        if (opcode == Opcode::WindowCreate || opcode == Opcode::WindowMeta) {
            const auto role = reader.u8(), state = reader.u8();
            const auto flags = reader.u16();
            surface.role = surface_role(role);
            surface.counted = flags & 4;
            surface.modal = flags & 2;
            surface.owner = reader.u64();
            // Validate remote ownership before making native transient links.
            for (auto ancestor = surface.owner; ancestor; ) {
                if (ancestor == id) return WireError::InvalidState;
                const auto parent = views_.find(ancestor);
                if (parent == views_.end()) return WireError::InvalidState;
                ancestor = parent->second.surface.owner;
            }
            reader.take(30);
            surface.title = reader.counted();
            surface.active = state == 1;
            if (!surface.active) view.width = view.height = 0;
            return notice(opcode, surface);
        }
        if (opcode == Opcode::WindowGeometry) {
            if (view.width) return WireError::InvalidState;
            surface.x = reader.i32();
            surface.y = reader.i32();
            reader.take(8);
            view.width = reader.u32();
            view.height = reader.u32();
            return notice(opcode, surface);
        }
        if (job_ && !job_->cursor && job_->frame.id == id) {
            invalidated_ = true;
            auto expected = Gate::Open;
            job_->gate.compare_exchange_strong(expected, Gate::Revoked);
        }
        if (opcode == Opcode::SourceInvalidate) {
            surface.epoch = reader.u64();
            surface.active = reader.u16() == 1; // Geometry changes invalidate pixels without unmapping the widget.
            if (surface.epoch <= epoch) return WireError::InvalidState;
            view.width = view.height = 0;
            clear_refresh(view);
            view.awaiting = true;
        }
        const auto error = notice(opcode, surface);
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
        case Opcode::SourceInvalidate: case Opcode::ManagedCount:
            if (!last_event_) profile_ = peer.selection()->effective;
            return window_fact(opcode, payload);
        case Opcode::Offer: {
            Reader reader(payload);
            const auto id = reader.u64();
            const auto* info = peer.transfers()->descriptor(id);
            if (job_ || !info) return WireError::InvalidState;
            if (info->kind == MediaKind::Cursor) {
                auto job = std::make_shared<Job>();
                job->cursor = true;
                job->transfer = id;
                job->length = info->encoded;
                job->decoded_length = info->compressed ? info->decoded : 0;
                job->frame.id = info->source;
                job->frame.width = info->width;
                job->frame.height = info->height;
                reader.take(40);
                job->hot_x = reader.u16();
                job->hot_y = reader.u16();
                job->cursor_charge = pool_.reserve(3ULL * info->decoded);
                job->prepared = true;
                invalidated_ = false;
                std::lock_guard<std::mutex> lock(mutex_);
                job_ = std::move(job);
                return WireError::None;
            }
            const auto found = views_.find(info->source);
            if (found == views_.end()) return WireError::InvalidState;
            auto& view = found->second;
            if (info->epoch != view.surface.epoch || (info->request && view.refresh != info->request) ||
                info->width != view.width || info->height != view.height || !view.width) return WireError::InvalidState;
            invalidated_ = false;
            const bool region = info->kind == MediaKind::Region;
            reader.take(region ? 60 : 68);
            const auto stride = region ? 0 : reader.u32();
            const auto format = reader.u8();
            auto job = std::make_shared<Job>();
            job->transfer = id;
            job->length = info->encoded;
            job->decoded_length = info->compressed ? info->decoded : 0;
            if (info->request) job->refresh_start = view.refresh_start;
            job->frame = {identity_, info->source, info->epoch, info->generation, info->sequence,
                          info->capture, info->request, info->width, info->height, stride,
                          format == 2 ? s04::FullFrame::Format::PremultipliedRgba32 : s04::FullFrame::Format::Rgb24};
            if (region) {
                const auto count = reader.u16(); // Already bounded by the wire validator.
                job->frame.regions.reserve(count);
                for (unsigned i = 0; i < count; ++i) {
                    job->frame.regions.push_back({reader.u32(), reader.u32(), reader.u32(), reader.u32(), reader.u32()});
                }
            }
            if (!reader.done()) return WireError::InvalidPayload;
            std::lock_guard<std::mutex> lock(mutex_);
            job_ = std::move(job);
            return WireError::None;
        }
        case Opcode::End:
            if (!job_) return WireError::InvalidState;
            // End was validated by the ledger. Further application bytes
            // cannot touch the assembly shared with the GUI.
            job_->assembled = Clock::now();
            job_->ready = true;
            return WireError::None;
        case Opcode::Abort:
            if (job_) {
                auto expected = Gate::Open;
                job_->gate.compare_exchange_strong(expected, Gate::Revoked);
            }
            return WireError::None;

        default: return WireError::None;
        }
    }

    void service_transfer(SessionController& peer, Deadline now) {
        if (!job_ || peer.ended()) return;
        auto& job = *job_;
        auto* ledger = peer.transfers();
        const auto progress = ledger->progress(job.transfer);
        if (!progress) return;
        if (!deadline_) deadline_.emplace(now);
        const auto limit = deadline_->observe(*progress, now);
        if (limit != MediaDeadline::Live && !job.timed_out) {
            job.timed_out = true;
            ++timeouts_;
        }
        if (limit == MediaDeadline::Timeout || limit == MediaDeadline::Settlement) {
            peer.media_failure(limit == MediaDeadline::Timeout ? 9 : 10, now);
            return;
        }
        const bool stop = peer.stopping() || invalidated_ || limit == MediaDeadline::Cancel;
        if (stop) {
            auto expected = Gate::Open;
            job.gate.compare_exchange_strong(expected, Gate::Revoked);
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
                job.gate = Gate::Revoked;
                finish_transfer(peer, job, false, now, S::Rejected);
                return;
            }
            job.loan = ledger->hold_object(job.transfer);
            // Construct at the final size. Growing an empty string in place
            // may overallocate for small compressed regions.
            job.bytes = std::string(job.length, '\0');
            job.decoded = std::string(job.decoded_length, '\0');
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
        if (stop && !progress->canceled && job.gate == Gate::Revoked && !progress->barrier) {
            if (!peer.media_control({Opcode::Cancel, job.transfer, 0, MediaReason::Canceled}, now)) return;
        }
        if (progress->complete > progress->credited) {
            if (!peer.media_control({Opcode::CreditReturn, job.transfer, progress->complete}, now)) return;
        }
        if (!progress->barrier || !job.gui_done) return;
        const bool accepted = !progress->canceled && job.accepted &&
            ledger->present(job.transfer, job.cursor ? job.cursor_charge : job.permit->reservation(), [](const MediaOffer&) { return true; }) == WireError::None;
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
        job.permit.reset(); // Persistent Qt backing keeps its own copy of the charge.
        if (settled && accepted && job.first) peer.first_content_accepted(now);
        finish_transfer(peer, job, accepted, now, progress->canceled ? S::Canceled : S::Discarded);
    }

    void finish_transfer(SessionController& peer, const Job& job, bool accepted, Deadline now, S::Field unsuccessful) {
        const bool region = !job.frame.regions.empty();
        auto found = views_.find(job.frame.id);
        if (!job.cursor && found != views_.end() && !invalidated_) {
            if (!region && accepted) found->second.awaiting = false;
            if (job.frame.request) {
                clear_refresh(found->second);
                if (!accepted) notice(Opcode::RequestState, found->second.surface);
            }
        }
        if (region && !accepted && found != views_.end() && !found->second.awaiting && !peer.stopping() && !peer.ended() && !invalidated_) {
            found->second.awaiting = true;
            std::string request;
            append(request, job.frame.id);
            append(request, job.frame.epoch);
            append(request, job.frame.generation);
            append(request, std::uint16_t{3}); // Lost update dependency.
            peer.publish(Opcode::ResyncRequired, request, now);
        }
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
                stats_.times[S::Commit].add(job.committed_at - job.decoded_at);
                if (job.first) {
                    stats_[S::FirstCommit] = std::chrono::duration_cast<std::chrono::microseconds>(
                        job.committed_at - start_).count();
                }
                if (job.frame.request) stats_.times[S::Refresh].add(job.committed_at - job.refresh_start);
            }
        }
        job_.reset();
        read_ = 0;
        deadline_.reset();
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
        stats_[S::Pending] = job_ != nullptr;
        stats_[S::PendingBytes] = job_ ? job_->length : 0;
        stats_[S::PendingAge] = job_ ? us(now - job_->offered) : 0;
        if (auto* ledger = peer.transfers()) {
            stats_[S::Available] = ledger->available();
            stats_[S::Outstanding] = peer.selection()->effective.credit - ledger->available();
        }
        state_ = std::move(state);
    }

    void run(std::unique_ptr<SshChannel> channel, const LaunchOptions& launch, Deadline start) {
        try {
            Hello capabilities;
            if (lz4_available()) capabilities.supported |= lz4_capability;
            SessionController peer(Role::Client, start, launch.timing, launch.request, capabilities);
            FrameSink sink;
            sink.frame = [&](const Header& header, std::string_view body) {
                return on_frame(peer, header.opcode, body);
            };
            sink.begin_chunk = [&](const ChunkPrefix& chunk) {
                if (!job_ || chunk.transfer != job_->transfer || chunk.offset != read_ ||
                    chunk.bytes > job_->bytes.size() - read_) return WireError::TransferState;
                return WireError::None;
            };
            sink.chunk_data = [&](std::string_view data, bool) {
                if (!job_ || data.size() > job_->bytes.size() - read_) return WireError::TransferState;
                if (!read_) job_->first_chunk = Clock::now();
                std::memcpy(job_->bytes.data() + read_, data.data(), data.size());
                read_ += data.size();
                return WireError::None;
            };
            peer.enable_media(pool_, std::move(sink));
            do {
                const auto now = Clock::now();
                if (const auto stop = stop_reason_.load()) peer.request_stop(stop, now);
                send_action(peer, now);
                advance_client(*channel, peer, now);
                service_transfer(peer, now);
                // A transfer deadline can end the session after the normal
                // I/O pass. Reap SSH before publishing the terminal status.
                if (peer.ended() && !peer.local_cleanup_complete().has_value()) {
                    advance_client(*channel, peer, now);
                }
                snapshot(*channel, peer, launch.request.debug);
                if (!peer.ended()) std::this_thread::sleep_for(2ms);
            } while (!peer.ended());
        } catch (...) {
            channel->stop();
            std::lock_guard<std::mutex> lock(mutex_);
            state_.ended = true;
        }
    }

    ReservationPool pool_;
    s04::SessionIdentity identity_;
    const Deadline start_;
    const bool show_damage_;
    SessionStats stats_;
    std::uint64_t refreshes_ = 0, refresh_pending_ = 0, timeouts_ = 0, warnings_ = 0;
    std::mutex mutex_;
    std::shared_ptr<Job> job_;
    WorkerState state_;
    std::atomic<unsigned> stop_reason_{0};
    std::unique_ptr<s04::Presentation> gui_;
    std::deque<s04::Action> actions_;
    std::deque<Notice> notices_;
    std::map<std::pair<bool, unsigned>, std::uint64_t> held_;
    std::map<std::uint64_t, s04::Action> pending_;
    std::map<std::uint64_t, View> views_;
    Profile profile_{};
    std::uint64_t last_event_ = 0, newest_ = 0;
    bool invalidated_ = false;
    std::size_t read_ = 0;
    std::optional<TransferDeadline> deadline_;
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
    GraphicalWorker backend(std::move(channel), launch, start);
    std::atomic<bool> finished{false};
    int result = 1;
    // A slow paint must not prevent terminal loss from reaching the SSH
    // owner. The GUI, local IPC, and protocol keep separate event loops.
    std::thread ipc([&] {
        try {
            result = serve_worker(std::move(launcher), launch, backend);
        } catch (...) {
            backend.stop(4, Clock::now());
        }
        finished = true;
    });
    try {
        while (!finished) {
            backend.service_gui();
            std::this_thread::sleep_for(2ms);
        }
    } catch (...) {
        backend.stop(4, Clock::now());
    }
    ipc.join();
    return result;
}

}  // namespace xgshell::s01::local
