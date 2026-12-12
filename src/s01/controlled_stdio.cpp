#include "xgshell/s01/session_controller.hpp"
#include "xgshell/s01/session_supervisor.hpp"
#include "s01/capture_bridge.hpp"
#include "s01/transfer_deadline.hpp"
#include "protocol/bytes.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <poll.h>
#include <sys/random.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>

namespace xgshell::s01 {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

volatile std::sig_atomic_t interrupted = 0;

void on_interrupt(int) { interrupted = 1; }

bool configure_stdio() {
    struct sigaction action {};
    ::sigemptyset(&action.sa_mask);
    action.sa_handler = SIG_IGN;
    if (::sigaction(SIGPIPE, &action, nullptr) != 0) return false;
    action.sa_handler = on_interrupt;
    for (const int signal : {SIGHUP, SIGINT, SIGTERM}) {
        if (::sigaction(signal, &action, nullptr) != 0) return false;
    }
    for (const int fd : {STDIN_FILENO, STDOUT_FILENO}) {
        const auto flags = ::fcntl(fd, F_GETFL);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) return false;
    }
    return true;
}

std::optional<SessionResources> private_resources() {
    std::array<unsigned char, 16> random{};
    if (::getrandom(random.data(), random.size(), GRND_NONBLOCK) != static_cast<ssize_t>(random.size())) {
        return std::nullopt;
    }
    std::string leaf = "xgshell-";
    constexpr char hex[] = "0123456789abcdef";
    for (const auto byte : random) {
        leaf.push_back(hex[byte >> 4]);
        leaf.push_back(hex[byte & 15]);
    }
    const auto* parent = std::getenv("XDG_RUNTIME_DIR");
    if (!parent || !*parent) parent = std::getenv("TMPDIR");
    if (!parent || !*parent) parent = "/tmp";
    const auto dir = fs::path(parent) / leaf;
    if (!dir.is_absolute() || dir != dir.lexically_normal()) return std::nullopt;
    SessionResources resources;
    resources.runtime_directory = dir.string();
    resources.xauthority = (dir / "authority").string();
    resources.wm_config = (dir / "openbox.xml").string();
    resources.private_wm_config = true;
    return resources;
}

bool display_alive(SessionSupervisor& supervisor) {
    for (const auto& process : supervisor.processes()) {
        if (process.kind != ProcessKind::ApplicationGroup && !supervisor.still_owned(process)) return false;
    }
    return true;
}

struct RuntimeResult {
    RemoteExit exit{RemoteExitKind::Failure, 0, true};
    std::uint16_t error_stage = 1;
    std::uint16_t error_code = 0;
};

class RuntimeOwner {
public:
    RuntimeOwner(bool graphics, protocol::ReservationPool pool) : graphics_(graphics), capture_(std::move(pool)) {}
    ~RuntimeOwner() {
        cancel();
        if (worker_.joinable()) worker_.join();
    }
    void start(protocol::LaunchRequest launch) {
        worker_ = std::thread([this, launch = std::move(launch)] { run(launch); });
    }
    void cancel() { canceled_ = true; }
    unsigned stage() const { return stage_.load(); }
    const RuntimeResult* result() const { return finished_.load() ? &result_ : nullptr; }
    bool started() const { return worker_.joinable(); }
    CaptureBridge& capture() { return capture_; }

private:
    void supervise(SessionSupervisor& supervisor, const protocol::LaunchRequest& launch) {
        const auto canceled = [&] { return canceled_.load(); };
        if (!supervisor.start_xvfb(launch.width, launch.height, 24, nullptr, canceled) ||
            !supervisor.check_readiness(false, canceled) || canceled() ||
            !supervisor.start_openbox(nullptr) || !supervisor.check_readiness(true, canceled)) {
            result_.error_stage = 3;
            result_.error_code = 6;
            return;
        }
        stage_ = 3;
        if (canceled()) return;
        if (graphics_ && !capture_.start(supervisor.resources())) {
            result_.error_stage = 3;
            result_.error_code = 13;
            return;
        }
        std::vector<std::string> argv{launch.executable};
        argv.insert(argv.end(), launch.arguments.begin(), launch.arguments.end());
        if (!supervisor.launch_application(argv, nullptr)) {
            result_.error_stage = 4;
            result_.error_code = 7;
            return;
        }
        stage_ = 5; // The protocol owner publishes both ordered stages.
        while (!canceled()) {
            std::optional<ApplicationExit> application;
            if (!display_alive(supervisor)) {
                result_.error_stage = 5;
                result_.error_code = 6;
                return;
            }
            if (!supervisor.application_outcome(application)) {
                result_.error_stage = 7;
                result_.error_code = 12;
                return;
            }
            if (application) {
                result_.exit = {RemoteExitKind::Normal,
                                application->signaled ? -application->status : application->status, true};
                return;
            }
            if (graphics_ && !capture_.step()) {
                if (capture_.retired()) result_.exit = {RemoteExitKind::Stopped, 0, true};
                else {
                    result_.error_stage = 5;
                    result_.error_code = 13;
                }
                return;
            }
            std::this_thread::sleep_for(20ms);
        }
    }

    void run(const protocol::LaunchRequest& launch) {
        std::unique_ptr<SessionSupervisor> supervisor;
        try {
            auto resources = private_resources();
            if (resources) {
                supervisor = std::make_unique<SessionSupervisor>(std::move(*resources));
                supervise(*supervisor, launch);
            } else {
                result_.error_stage = 3;
                result_.error_code = 5;
            }
        } catch (...) {
            result_.error_stage = 7;
            result_.error_code = 12;
        }
        if (canceled_) {
            result_.error_code = 0;
            result_.exit = {RemoteExitKind::Stopped, 0, true};
        }
        if (supervisor) {
            try {
                const bool source = capture_.stop();
                const bool runtime = supervisor->stop_ordered().complete && supervisor->cleanup_owned_files();
                result_.exit.cleanup_complete = source && runtime;
            } catch (...) {
                result_.exit.cleanup_complete = false;
            }
        }
        finished_ = true;
    }

    std::atomic<bool> canceled_{false}, finished_{false};
    std::atomic<unsigned> stage_{2};
    RuntimeResult result_;
    bool graphics_;
    CaptureBridge capture_;
    std::thread worker_;
};

class VisibleSlice {
public:
    protocol::WireError receive(RuntimeOwner& runtime, SessionController& peer, protocol::Opcode opcode,
                                 std::string_view bytes, Deadline now) {
        using namespace protocol;
        if (opcode == Opcode::ResyncRequired) {
            Reader fields(bytes);
            const auto id = fields.u64(), epoch = fields.u64(), generation = fields.u64();
            if (id != source_ || epoch != epoch_ || generation > generation_) return WireError::InvalidState;
            if (generation == generation_ && accepted_ && !peer.stopping() && !needs_full_) {
                needs_full_ = true;
                if (awaiting_update_) {
                    runtime.capture().request_update(true);
                    recovery_due_ = now + recovery_budget;
                }
            }
            return WireError::None;
        }
        if (opcode == Opcode::Settled || opcode == Opcode::Reject) {
            Reader fields(bytes);
            if (fields.u64() != transfer_ || !deadline_) return WireError::None;
            bool accepted = false;
            if (opcode == Opcode::Settled) {
                fields.u32();
                accepted = fields.u8() == static_cast<unsigned>(MediaOutcome::Accepted);
            }
            if (accepted && sequence_) recovery_attempts_ = 0;
            accepted_ = accepted_ || accepted;
            needs_full_ = !accepted;
            deadline_.reset();
            return WireError::None;
        }
        if (opcode != Opcode::WindowRequest) return WireError::None;
        Reader reader(bytes);
        const auto request = reader.u64(), id = reader.u64(), epoch = reader.u64();
        const auto action = reader.u8();
        const bool valid = action == 1 && accepted_ &&
            !peer.stopping() && !runtime.capture().retired() && id == source_ && epoch == epoch_ && can_close_;
        if (valid) runtime.capture().request_close();
        std::string reply;
        append(reply, request);
        append(reply, static_cast<std::uint8_t>(valid ? 2 : 3));
        append(reply, static_cast<std::uint16_t>(valid ? 0 : 4));
        return peer.publish(Opcode::RequestState, reply, now) ? WireError::None : WireError::InvalidState;
    }
    void advance(RuntimeOwner& runtime, SessionController& peer, Deadline now) {
        using namespace protocol;
        if (!peer.transfers() || peer.stage() < 5 || peer.ended()) return;
        const bool lost = runtime.capture().retired() || runtime.result();
        if (!deadline_ && !peer.stopping() && !lost) {
            auto window = runtime.capture().take();
            if (window) {
                awaiting_update_ = false;
                if (!source_) {
                    if (!peer.publish(Opcode::WindowCreate, window_created(*window), now) ||
                        !peer.publish(Opcode::WindowGeometry, window_geometry(*window), now) ||
                        !peer.publish(Opcode::ManagedCount, window_count(*window), now)) return;
                    source_ = window->id;
                    epoch_ = window->epoch;
                    can_close_ = window->can_close;
                }
                if (needs_full_ && window->region) {
                    if (!recovery_due_) {
                        runtime.capture().request_update(true);
                        recovery_due_ = now + recovery_budget;
                    }
                    awaiting_update_ = true;
                    return;
                }
                if (window->region) {
                    ++sequence_;
                } else {
                    sequence_ = 0;
                    ++generation_;
                    // Bound consecutive repairs of an unstable baseline.
                    if (generation_ > 1 && ++recovery_attempts_ > 2) {
                        peer.media_failure(13, now);
                        return;
                    }
                }
                const auto descriptor = raw_offer(*window, ++transfer_, generation_, sequence_);
                if (!peer.offer(descriptor, std::move(window->charge), std::move(window->pixels), now)) return;
                deadline_.emplace(now);
                if (!window->region) recovery_due_.reset();
            } else if (accepted_ && !awaiting_update_) {
                runtime.capture().request_update(needs_full_);
                awaiting_update_ = true;
                if (needs_full_) recovery_due_ = now + recovery_budget;
            }
        }
        if (recovery_due_ && now >= *recovery_due_ && !lost && !peer.stopping()) {
            peer.media_failure(9, now);
            return;
        }
        if (source_ && lost && !fenced_ && !peer.stopping()) {
            std::string body;
            append(body, std::uint64_t{4});
            append(body, source_);
            append(body, epoch_);
            append(body, epoch_ + 1);
            append(body, std::uint16_t{1});
            if (!peer.publish(Opcode::SourceInvalidate, body, now)) return;
            fenced_ = true;
        }
        if (!deadline_) return;
        auto progress = peer.transfers()->progress(transfer_);
        if (!progress) return;
        const auto deadline = deadline_->observe(*progress, now);
        if (deadline == MediaDeadline::Timeout || deadline == MediaDeadline::Settlement) {
            peer.media_failure(deadline == MediaDeadline::Timeout ? 9 : 10, now);
            return;
        }
        if (!progress->barrier && !progress->canceled &&
            (deadline == MediaDeadline::Cancel || peer.stopping() || lost)) peer.transfers()->cancel_send(transfer_);
        progress = peer.transfers()->progress(transfer_);
        if (!peer.outgoing().empty() || !progress->admitted || progress->barrier) return;
        if (progress->canceled) {
            peer.media_control({Opcode::Abort, transfer_, progress->complete, MediaReason::Canceled}, now);
        } else if (progress->complete == peer.transfers()->descriptor(transfer_)->encoded) {
            peer.media_control({Opcode::End, transfer_, progress->complete}, now);
        } else {
            peer.select_media(transfer_, now);
        }
    }
private:
    // The local bridge drains in bounded turns. Allow time for a full image
    // to cross it before starting the independent wire transfer deadline.
    static constexpr auto recovery_budget = 30s;
    std::optional<TransferDeadline> deadline_;
    std::optional<Deadline> recovery_due_;
    std::uint64_t source_ = 0, epoch_ = 0;
    std::uint64_t transfer_ = 0, generation_ = 0, sequence_ = 0;
    unsigned recovery_attempts_ = 0;
    bool awaiting_update_ = false, needs_full_ = false;
    bool fenced_ = false;
    bool can_close_ = false;
    bool accepted_ = false;
};

void publish_progress(RuntimeOwner& runtime, SessionController& peer, Deadline now) {
    const unsigned current = runtime.stage();
    while (!peer.stopping() && !peer.ended() && current >= 3 && peer.stage() < current) {
        if (!peer.report_stage(peer.stage() == 0 ? 3 : peer.stage() + 1, now)) break;
    }
    if (const auto* result = runtime.result(); result && !peer.ended() &&
        (!peer.transfers() || !peer.transfers()->has_active())) {
        if (result->error_code && !peer.stopping()) peer.report_error(result->error_stage, result->error_code, now);
        auto exit = result->exit;
        if (peer.failure() != SessionFailure::None) exit = {RemoteExitKind::Failure, 0, exit.cleanup_complete};
        peer.report_exit(exit, now);
    }
}

}  // namespace

int run_controlled_stdio_session(SessionTiming timing, bool graphics) {
    if (!configure_stdio()) return 1;
    SessionController peer(protocol::Role::Server, Clock::now(), timing);
    protocol::ReservationPool pool(128U * 1024U * 1024U);
    RuntimeOwner runtime(graphics, pool);
    VisibleSlice slice;
    if (graphics) {
        protocol::FrameSink sink;
        sink.frame = [&](const protocol::Header& header, std::string_view body) {
            return slice.receive(runtime, peer, header.opcode, body, Clock::now());
        };
        peer.enable_media(pool, std::move(sink));
    }
    bool input_open = true, output_open = true;
    std::optional<Deadline> final_flush;

    for (;;) {
        const auto now = Clock::now();
        peer.tick(now);
        if (interrupted && input_open) {
            input_open = false;
            peer.transport_lost(output_open, now);
        }
        if (peer.stopping() || peer.ended()) {
            runtime.cancel();
            if (!peer.ended() && !runtime.started()) {
                const auto kind = peer.failure() == SessionFailure::None ? RemoteExitKind::Stopped : RemoteExitKind::Failure;
                peer.report_exit({kind, 0, true}, now);
            }
        } else if (peer.launch() && !runtime.started()) {
            try {
                runtime.start(*peer.launch());
            } catch (...) {
                peer.report_error(3, 12, now);
                peer.report_exit({RemoteExitKind::Failure, 0, true}, now);
            }
        }
        publish_progress(runtime, peer, now);
        if (graphics) slice.advance(runtime, peer, now);
        if (peer.ended()) {
            if (!final_flush) final_flush = now + 500ms;
            if ((!runtime.started() || runtime.result()) &&
                (!output_open || peer.outgoing().empty() || now >= *final_flush)) break;
        }

        pollfd fds[] = {{input_open && !peer.ended() ? STDIN_FILENO : -1, POLLIN, 0},
                        {output_open && !peer.outgoing().empty() ? STDOUT_FILENO : -1, POLLOUT, 0}};
        const auto ready = ::poll(fds, 2, 20);
        if (ready < 0 && errno != EINTR) {
            input_open = output_open = false;
            peer.transport_lost(false, Clock::now());
        }
        if (fds[0].revents) {
            char bytes[16384];
            const auto count = ::read(STDIN_FILENO, bytes, sizeof(bytes));
            if (count > 0) peer.receive({bytes, static_cast<std::size_t>(count)}, Clock::now());
            else if (count == 0 || (errno != EAGAIN && errno != EINTR)) {
                input_open = false;
                peer.transport_lost(output_open, Clock::now());
            }
        }
        if (fds[1].revents && !peer.outgoing().empty()) {
            const auto bytes = peer.outgoing();
            const auto count = ::write(STDOUT_FILENO, bytes.data(), bytes.size());
            if (count > 0) peer.written(static_cast<std::size_t>(count), Clock::now());
            else if (count == 0 || (errno != EAGAIN && errno != EINTR)) {
                output_open = false;
                peer.transport_lost(false, Clock::now());
            }
        }
    }

    const auto* result = runtime.result();
    return result && result->exit.cleanup_complete && result->exit.kind != RemoteExitKind::Failure &&
           peer.failure() == SessionFailure::None ? 0 : 1;
}

}  // namespace xgshell::s01
