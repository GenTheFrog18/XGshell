#include "s01/local_worker.hpp"
#include "s01/transfer_deadline.hpp"

#include "protocol/bytes.hpp"
#include "xgshell/s04/presentation.hpp"

#include <QApplication>

#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

namespace xgshell::s01::local {
namespace {

using namespace protocol;
using namespace std::chrono_literals;

// The protocol thread owns the ledger and assembly writes. The GUI thread
// only reads complete bytes. A single atomic decides commit versus revocation
// at the final GUI boundary, after the copy and before widget state changes.
enum class Gate { Open, Revoked, Committed };
struct Job {
    s04::Surface surface;
    s04::FullFrame frame;
    Profile profile;
    std::uint64_t transfer = 0;
    std::uint32_t length = 0;
    std::atomic<Gate> gate{Gate::Open};
    std::atomic<bool> ready{false}, gui_done{false}, fenced{false};
    std::atomic<std::uint64_t> fence_epoch{0};
    bool prepared = false, accepted = false, first = false;
    std::shared_ptr<const s04::FullPermit> permit;
    Reservation loan;
    std::string bytes;
};

class GraphicalWorker final : public WorkerBackend {
public:
    GraphicalWorker(std::unique_ptr<SshChannel> channel, const LaunchOptions& launch, Deadline start)
        : pool_(160U * 1024U * 1024U), identity_(launch.id),
          io_([this, link = std::move(channel), launch, start]() mutable {
              run(std::move(link), launch, start);
          }) {}
    ~GraphicalWorker() override {
        stop_reason_ = 2;
        io_.join();
    }

    WorkerState advance(Deadline) override {
        std::lock_guard<std::mutex> lock(mutex_);
        auto snapshot = state_;
        state_.diagnostic.clear();
        return snapshot;
    }
    void service_gui() {
        std::shared_ptr<Job> job;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            job = job_;
        }
        if (job) service_widget(*job);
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
        if (!gui_started_) {
            gui_started_ = true;
            s04::PresentStatus status{};
            gui_ = s04::Presentation::open(identity_, job.profile, pool_, status);
            if (gui_) gui_->on_close([this](auto, auto) { close_requested_ = true; });
            s04::PreparedFull prepared{s04::PresentStatus::Invalid, {}};
            if (gui_ && gui_->announce(job.surface) == s04::PresentStatus::Accepted &&
                gui_->geometry(job.frame.id, job.frame.epoch, job.frame.width, job.frame.height) ==
                    s04::PresentStatus::Accepted) {
                prepared = gui_->prepare(job.frame);
            }
            std::lock_guard<std::mutex> lock(mutex_);
            job.permit = std::move(prepared.permit);
            job.prepared = true;
        }
        if (job.fenced && !gui_fenced_) {
            gui_fenced_ = true;
            if (gui_) gui_->withdraw(job.frame.id, job.fence_epoch);
        }
        if (job.gui_done) return;
        if (job.gate == Gate::Revoked) {
            if (gui_ && job.permit) gui_->cancel(job.permit);
            job.gui_done = true;
        } else if (job.ready) {
            const auto result = gui_->commit(job.permit, job.bytes, [&] {
                auto expected = Gate::Open;
                return job.gate.compare_exchange_strong(expected, Gate::Committed);
            });
            job.accepted = result.status == s04::PresentStatus::Accepted;
            job.first = result.first.has_value();
            job.gui_done = true;
        }
    }

    static s04::SurfaceRole surface_role(unsigned role) {
        if (role == 1) return s04::SurfaceRole::Normal;
        if (role == 2) return s04::SurfaceRole::Dialog;
        return s04::SurfaceRole::Tool;
    }

    WireError window_fact(Opcode opcode, std::string_view payload) {
        Reader reader(payload);
        const auto event = reader.u64();
        if (event != last_event_ + 1) return WireError::InvalidState;
        last_event_ = event;
        if (opcode == Opcode::ManagedCount) return WireError::None;
        const auto id = reader.u64(), epoch = reader.u64();
        if (opcode == Opcode::WindowCreate) {
            if (surface_.id) return WireError::InvalidState;
            const auto role = reader.u8(), state = reader.u8();
            const auto flags = reader.u16();
            if (role < 1 || role > 5 || state != 1 || !(flags & 4) || !(flags & 1)) return WireError::InvalidPayload;
            surface_ = {id, epoch, surface_role(role), reader.u64(), true, "XGshell remote window"};
            return WireError::None;
        }
        if (id != surface_.id || epoch != surface_.epoch) return WireError::InvalidState;
        if (opcode == Opcode::WindowGeometry) {
            if (geometry_width_) return WireError::InvalidState;
            reader.take(16);
            geometry_width_ = reader.u32();
            geometry_height_ = reader.u32();
        } else {
            const auto next = opcode == Opcode::SourceInvalidate ? reader.u64() : epoch + 1;
            invalidated_ = true;
            if (job_) {
                job_->fence_epoch = next;
                job_->fenced = true;
                auto expected = Gate::Open;
                job_->gate.compare_exchange_strong(expected, Gate::Revoked);
            }
        }
        return WireError::None;
    }

    WireError on_frame(SessionController& peer, Opcode opcode, std::string_view payload) {
        switch (opcode) {
        case Opcode::WindowCreate: case Opcode::WindowGeometry: case Opcode::WindowDestroy:
        case Opcode::SourceInvalidate: case Opcode::ManagedCount:
            return window_fact(opcode, payload);
        case Opcode::Offer: {
            Reader reader(payload);
            const auto id = reader.u64();
            const auto* info = peer.transfers()->descriptor(id);
            if (job_ || !info || info->kind != MediaKind::Full || info->compressed ||
                info->request || info->source != surface_.id || info->epoch != surface_.epoch ||
                info->width != geometry_width_ || info->height != geometry_height_ || !geometry_width_ || invalidated_) {
                return WireError::InvalidState;
            }
            reader.take(68);
            const auto stride = reader.u32();
            const auto format = reader.u8();
            if (!reader.done()) return WireError::InvalidPayload;
            auto job = std::make_shared<Job>();
            job->surface = surface_;
            job->profile = peer.selection()->effective;
            job->transfer = id;
            job->length = info->encoded;
            job->frame = {identity_, info->source, info->epoch, info->generation, info->sequence,
                          info->capture, info->request, info->width, info->height, stride,
                          format == 2 ? s04::FullFrame::Format::PremultipliedRgba32 : s04::FullFrame::Format::Rgb24};
            std::lock_guard<std::mutex> lock(mutex_);
            job_ = std::move(job);
            return WireError::None;
        }
        case Opcode::End:
            if (!job_) return WireError::InvalidState;
            // End was validated by the ledger. Further application bytes
            // cannot touch the assembly shared with the GUI.
            job_->ready = true;
            return WireError::None;
        case Opcode::Abort:
            if (job_) {
                auto expected = Gate::Open;
                job_->gate.compare_exchange_strong(expected, Gate::Revoked);
            }
            return WireError::None;
        case Opcode::WindowMeta: case Opcode::CursorState:
            return WireError::InvalidState;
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
            bool prepared = false;
            bool reserved = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                prepared = job.prepared;
                reserved = static_cast<bool>(job.permit);
            }
            if (!prepared && !stop) return;
            if (stop || !reserved || ledger->reserve_receive(job.transfer, 0, [](const MediaOffer&) {
                    return true; // The GUI already checked this exact offer's identity and geometry.
                }) != WireError::None) {
                peer.media_control({Opcode::Reject, job.transfer, 0,
                                    stop ? MediaReason::Canceled : MediaReason::Resource}, now);
                job.gate = Gate::Revoked;
                return;
            }
            job.loan = ledger->hold_object(job.transfer);
            job.bytes.resize(job.length);
            peer.media_control({Opcode::Admit, job.transfer}, now);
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
            ledger->present(job.transfer, job.permit->reservation(), [](const MediaOffer&) { return true; }) == WireError::None;
        std::string{}.swap(job.bytes);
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
        state_ = std::move(state);
    }

    void run(std::unique_ptr<SshChannel> channel, const LaunchOptions& launch, Deadline start) {
        try {
            SessionController peer(Role::Client, start, launch.timing, launch.request);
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
                std::memcpy(job_->bytes.data() + read_, data.data(), data.size());
                read_ += data.size();
                return WireError::None;
            };
            peer.enable_media(pool_, std::move(sink));
            do {
                const auto now = Clock::now();
                if (const auto stop = stop_reason_.load()) peer.request_stop(stop, now);
                if (close_requested_.exchange(false) && job_) peer.request_window_close(job_->frame.id, job_->frame.epoch);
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
    std::mutex mutex_;
    std::shared_ptr<Job> job_;
    WorkerState state_;
    std::atomic<unsigned> stop_reason_{0};
    std::atomic<bool> close_requested_{false};
    std::unique_ptr<s04::Presentation> gui_;
    bool gui_started_ = false, gui_fenced_ = false;
    s04::Surface surface_;
    unsigned geometry_width_ = 0, geometry_height_ = 0;
    std::uint64_t last_event_ = 0;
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
