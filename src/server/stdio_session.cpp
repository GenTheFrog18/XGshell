#include "xgshell/server/session_supervisor.hpp"
#include "xgshell/audio/audio_device.hpp"
#include "xgshell/protocol/block_codec.hpp"
#include "xgshell/transport/session_controller.hpp"
#include "common/host_quota.hpp"
#include "common/posix_utils.hpp"
#include "protocol/bytes.hpp"
#include "server/capture_bridge.hpp"
#include "server/session_resume.hpp"
#include "transport/transfer_deadline.hpp"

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
#include <sys/uio.h>
#include <thread>
#include <unistd.h>

namespace xgshell::server {
namespace {

using common::ApplicationExit;
using common::HostQuota;
using common::ProcessKind;
using common::SessionResources;
using common::UniqueFd;
using common::fill_random;
using common::hex_encode;
using common::remote_media_mib;
using common::remote_quota_mib;
using common::set_nonblocking;
using transport::Deadline;
using transport::MediaDeadline;
using transport::RemoteExit;
using transport::RemoteExitKind;
using transport::SessionController;
using transport::SessionFailure;
using transport::SessionTiming;
using transport::TransferDeadline;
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
        if (!set_nonblocking(fd)) return false;
    }
    return true;
}

std::optional<SessionResources> private_resources() {
    std::array<std::uint8_t, 16> random{};
    if (!fill_random(random)) return std::nullopt;
    const std::string leaf = "xgshell-" + hex_encode(random);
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
    void start(protocol::LaunchRequest launch, protocol::Profile profile,
               bool allow_lz4, bool allow_zstd, bool allow_zstd_delta, bool allow_pipelined,
               bool allow_audio_pb = false, bool allow_audio_mic = false, bool allow_jpeg = false) {
        worker_ = std::thread([this, launch = std::move(launch), profile,
                               allow_lz4, allow_zstd, allow_zstd_delta, allow_pipelined,
                               allow_audio_pb, allow_audio_mic, allow_jpeg] {
            run(launch, profile, allow_lz4, allow_zstd, allow_zstd_delta, allow_pipelined,
                allow_audio_pb, allow_audio_mic, allow_jpeg);
        });
    }
    void cancel() {
        canceled_ = true;
        capture_.notify_cmd_wake();
    }
    unsigned stage() const { return stage_.load(); }
    const RuntimeResult* result() const { return finished_.load() ? &result_ : nullptr; }
    bool started() const { return worker_.joinable(); }
    CaptureBridge& capture() { return capture_; }
    audio::RemoteAudioEngine* audio_engine() {
        std::lock_guard<std::mutex> lock(audio_mutex_);
        return audio_.get();
    }
    void configure_audio(const protocol::ParsedAudioConfig& cfg) {
        std::lock_guard<std::mutex> lock(audio_mutex_);
        pending_audio_cfg_ = cfg;
        if (audio_) audio_->configure(cfg);
    }
    void receive_mic(const protocol::ParsedAudioFrame& frame) {
        std::lock_guard<std::mutex> lock(audio_mutex_);
        if (audio_) audio_->receive_mic(frame);
    }
    bool pop_playback_audio(audio::OutgoingAudioFrame& out) {
        std::lock_guard<std::mutex> lock(audio_mutex_);
        return audio_ && audio_->pop_playback_frame(out);
    }

private:
    void supervise(SessionSupervisor& supervisor, const protocol::LaunchRequest& launch,
                   const protocol::Profile& profile, bool allow_lz4, bool allow_zstd,
                   bool allow_zstd_delta, bool allow_pipelined,
                   bool allow_audio_pb, bool allow_audio_mic, bool allow_jpeg) {
        const auto canceled = [&] { return canceled_.load(); };
        // Give Xvfb a 4K-capable virtual screen so Openbox never traps resized windows at startup size.
        const unsigned screen_w = std::min(profile.axis, std::max(launch.width, 3840U));
        const unsigned screen_h = std::min(profile.axis, std::max(launch.height, 2160U));
        if (!supervisor.start_xvfb(screen_w, screen_h, 24, nullptr, canceled) ||
            !supervisor.check_readiness(false, canceled) || canceled() ||
            !supervisor.start_openbox(nullptr) || !supervisor.check_readiness(true, canceled)) {
            result_.error_stage = 3;
            result_.error_code = 6;
            return;
        }
        stage_ = 3;
        if (canceled()) return;
        if (graphics_ && !capture_.start(supervisor.resources(), profile, allow_lz4, allow_zstd,
                                         allow_zstd_delta, allow_pipelined, quota_->descriptor(), allow_jpeg)) {
            result_.error_stage = 3;
            result_.error_code = 13;
            return;
        }
        std::vector<std::pair<std::string, std::string>> extra_env;
        if (graphics_ && (allow_audio_pb || allow_audio_mic)) {
            std::optional<protocol::ParsedAudioConfig> cfg;
            {
                std::lock_guard<std::mutex> lock(audio_mutex_);
                cfg = pending_audio_cfg_;
            }
            const bool lossless = cfg && cfg->mode == 2;
            auto eng = std::make_unique<audio::RemoteAudioEngine>(
                supervisor.resources().runtime_directory, allow_audio_pb, allow_audio_mic, lossless,
                [this] { capture_.notify_ready_wake(); });
            if (cfg) eng->configure(*cfg);
            if (eng->start()) {
                extra_env = eng->app_env();
                std::lock_guard<std::mutex> lock(audio_mutex_);
                audio_ = std::move(eng);
            }
        }
        std::vector<std::string> argv{launch.executable};
        argv.insert(argv.end(), launch.arguments.begin(), launch.arguments.end());
        if (!supervisor.launch_application(argv, nullptr, extra_env)) {
            result_.error_stage = 4;
            result_.error_code = 7;
            return;
        }
        auto next_outcome = Clock::now();
        std::optional<ApplicationExit> application;
        stage_ = 5;
        while (!canceled()) {
            if (!display_alive(supervisor)) {
                result_.error_stage = 5;
                result_.error_code = 6;
                return;
            }
            if (!application && Clock::now() >= next_outcome) {
                next_outcome = Clock::now() + 100ms;
                if (!supervisor.application_outcome(application)) {
                    result_.error_stage = 7;
                    result_.error_code = 12;
                    return;
                }
            }
            if (graphics_ && !capture_.step()) {
                result_.error_stage = 5;
                result_.error_code = capture_.error_code();
                return;
            }
            if (application && (!graphics_ || !capture_.managed())) {
                result_.exit = {RemoteExitKind::Normal,
                                application->signaled ? -application->status : application->status, true};
                return;
            }
            if (graphics_ && capture_.pipe_fd() >= 0) {
                pollfd watch[] = {
                    {capture_.pipe_fd(), POLLIN, 0},
                    {capture_.cmd_wake_fd(), POLLIN, 0},
                };
                const int ready = ::poll(watch, 2, 25);
                if (ready > 0 && (watch[1].revents & POLLIN)) capture_.drain_cmd_wake();
            } else {
                std::this_thread::sleep_for(25ms);
            }
        }
    }

    void run(const protocol::LaunchRequest& launch, const protocol::Profile& profile,
             bool allow_lz4, bool allow_zstd, bool allow_zstd_delta, bool allow_pipelined,
             bool allow_audio_pb, bool allow_audio_mic, bool allow_jpeg) {
        std::unique_ptr<SessionSupervisor> supervisor;
        try {
            if (graphics_) {
                quota_.emplace(remote_quota_mib);
                if (!*quota_) {
                    result_.error_stage = 3;
                    result_.error_code = 5;
                    finished_ = true;
                    return;
                }
            }
            auto resources = private_resources();
            if (resources) {
                supervisor = std::make_unique<SessionSupervisor>(std::move(*resources));
                supervise(*supervisor, launch, profile, allow_lz4, allow_zstd, allow_zstd_delta,
                          allow_pipelined, allow_audio_pb, allow_audio_mic, allow_jpeg);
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
        {
            std::unique_ptr<audio::RemoteAudioEngine> dying_audio;
            {
                std::lock_guard<std::mutex> lock(audio_mutex_);
                dying_audio = std::move(audio_);
            }
            if (dying_audio) dying_audio->stop();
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
        capture_.notify_ready_wake();
    }

    std::atomic<bool> canceled_{false}, finished_{false};
    std::atomic<unsigned> stage_{2};
    RuntimeResult result_;
    bool graphics_;
    std::optional<HostQuota> quota_;
    CaptureBridge capture_;
    std::mutex audio_mutex_;
    std::optional<protocol::ParsedAudioConfig> pending_audio_cfg_;
    std::unique_ptr<audio::RemoteAudioEngine> audio_;
    std::thread worker_;
};

class VisibleSlice {
public:
    protocol::WireError receive(RuntimeOwner& runtime, protocol::Opcode opcode,
                                 std::string_view bytes) {
        using namespace protocol;
        if (opcode == Opcode::Settled || opcode == Opcode::Reject) {
            Reader fields(bytes);
            const auto id = fields.u64();
            const auto found = active_.find(id);
            if (found == active_.end()) return WireError::None;
            if (opcode == Opcode::Settled) fields.u32();
            const bool accepted = opcode == Opcode::Settled &&
                fields.u8() == static_cast<unsigned>(MediaOutcome::Accepted);
            const auto info = found->second;
            active_.erase(found);
            std::string ack;
            append(ack, info.source);
            append(ack, static_cast<std::uint8_t>(info.cursor ? 1 : 0));
            append(ack, static_cast<std::uint8_t>(accepted ? 1 : 0));
            if (!runtime.capture().command(Opcode::Settled, ack)) return WireError::TransferResource;
        } else if (opcode == Opcode::WindowRequest || opcode == Opcode::RefreshRequest ||
                   opcode == Opcode::ResyncRequired || opcode == Opcode::Input) {
            if (!runtime.capture().command(opcode, bytes)) return WireError::TransferResource;
        } else if (opcode == Opcode::AudioConfig) {
            if (const auto cfg = parse_audio_config(bytes)) runtime.configure_audio(*cfg);
        } else if (opcode == Opcode::AudioFrame) {
            if (const auto fr = parse_audio_frame(bytes)) runtime.receive_mic(*fr);
        } else if (opcode == Opcode::QualityConfig) {
            if (const auto qcfg = parse_quality_config(bytes)) runtime.capture().set_quality(*qcfg);
        }
        return WireError::None;
    }

    void advance(RuntimeOwner& runtime, SessionController& peer, Deadline now) {
        using namespace protocol;
        if (!peer.transfers() || peer.stage() < 5 || peer.ended()) return;
        if (!peer.stopping() && !runtime.result()) {
            for (int i = 0; i < 8 && peer.can_batch_control(); ++i) {
                audio::OutgoingAudioFrame pkt;
                if (!runtime.pop_playback_audio(pkt)) break;
                ParsedAudioFrame wire_fr{pkt.stream, static_cast<std::uint8_t>(pkt.codec),
                                         pkt.sequence, pkt.timestamp, pkt.samples, pkt.payload};
                if (!peer.send_optional(Opcode::AudioFrame, payload_for(wire_fr))) break;
            }
        }
        while (!peer.stopping() && !runtime.result() && peer.can_batch_control()) {
            auto window = runtime.capture().take();
            if (!window) break;
            if (window->event != Opcode::Offer) {
                if (window->event == Opcode::WindowDestroy || window->event == Opcode::SourceInvalidate) {
                    Reader fields(window->payload);
                    fields.u64();
                    const auto src = fields.u64();
                    for (auto& [_, item] : active_) {
                        if (!item.cursor && item.source == src) item.fenced = true;
                    }
                    if (window->event == Opcode::WindowDestroy && peer.transfers()) {
                        peer.transfers()->forget_source(src);
                    }
                }
                if (!peer.publish(window->event, window->payload, now)) return;
            } else {
                // Drop offers for a source whose earlier transfer is already fenced or canceled to prevent protocol error.
                bool blocked_by_fenced = false;
                if (!window->cursor) {
                    for (const auto& [aid, item] : active_) {
                        if (!item.cursor && item.source == window->id) {
                            const auto prog = peer.transfers()->progress(aid);
                            if (item.fenced || (prog && prog->canceled)) {
                                blocked_by_fenced = true;
                                break;
                            }
                        }
                    }
                }
                if (blocked_by_fenced) {
                    std::string ack;
                    append(ack, window->id);
                    append(ack, static_cast<std::uint8_t>(0));
                    append(ack, static_cast<std::uint8_t>(0));
                    (void)runtime.capture().command(Opcode::Settled, ack);
                    continue;
                }
                const auto id = ++transfer_;
                const auto descriptor = image_offer(*window, id, window->generation, window->sequence);
                if (!peer.offer(descriptor, std::move(window->charge), std::move(window->pixels), now)) return;
                active_.emplace(id, Active{TransferDeadline(now), window->cursor ? 0 : window->id, window->cursor, false});
            }
        }
        for (auto& [id, item] : active_) {
            const bool lost = item.fenced || runtime.result();
            auto progress = peer.transfers()->progress(id);
            if (!progress) continue;
            const auto status = item.deadline.observe(*progress, now);
            if (status == MediaDeadline::Timeout || status == MediaDeadline::Settlement) {
                peer.media_failure(status == MediaDeadline::Timeout ? 9 : 10, now);
                return;
            }
            if (!progress->barrier && !progress->canceled &&
                (status == MediaDeadline::Cancel || peer.stopping() || lost)) {
                peer.transfers()->cancel_send(id);
            }
            progress = peer.transfers()->progress(id);
            if (!peer.can_batch_control() || !progress->admitted || progress->barrier) continue;
            if (progress->canceled) {
                peer.media_control({Opcode::Abort, id, progress->complete, MediaReason::Canceled}, now);
            } else if (progress->complete == peer.transfers()->descriptor(id)->encoded) {
                peer.media_control({Opcode::End, id, progress->complete}, now);
            }
        }
    }

    void reset_for_resume() {
        active_.clear();
    }

private:
    struct Active {
        TransferDeadline deadline;
        std::uint64_t source = 0;
        bool cursor = false;
        bool fenced = false;
    };
    std::map<std::uint64_t, Active> active_;
    std::uint64_t transfer_ = 0;
};

void publish_progress(RuntimeOwner& runtime, SessionController& peer, Deadline now) {
    const unsigned current = runtime.stage();
    while (!peer.stopping() && !peer.ended() && current >= 3 && peer.stage() < current) {
        if (!peer.report_stage(peer.stage() == 0 ? 3 : peer.stage() + 1, now)) break;
    }
    if (const auto* result = runtime.result(); result && !peer.ended() &&
        (peer.stopping() || !peer.transfers() || !peer.transfers()->has_active())) {
        if (result->error_code && !peer.stopping()) peer.report_error(result->error_stage, result->error_code, now);
        auto exit = result->exit;
        if (peer.failure() != SessionFailure::None) exit = {RemoteExitKind::Failure, 0, exit.cleanup_complete};
        peer.report_exit(exit, now);
    }
}

}  // namespace

int run_controlled_stdio_session(SessionTiming timing, bool graphics) {
    if (!configure_stdio()) return 1;
    protocol::Hello capabilities;
    if (graphics) {
        capabilities.ceiling = protocol::goyshell_profile();
        capabilities.supported |= protocol::pipelined_regions_capability |
                                  protocol::fast_small_push_capability;
        if (protocol::lz4_available()) capabilities.supported |= protocol::lz4_capability;
        if (protocol::zstd_available()) {
            capabilities.supported |= protocol::zstd_capability | protocol::zstd_delta_capability;
        }
        if (audio::pulse_runtime_available()) {
            capabilities.supported |= protocol::audio_playback_capability | protocol::audio_mic_capability;
        }
        if (protocol::jpeg_available()) {
            capabilities.supported |= protocol::video_jpeg_capability;
        }
        capabilities.supported |= protocol::session_resume_capability;
    }
    auto peer = std::make_unique<SessionController>(
        protocol::Role::Server, Clock::now(), timing, std::nullopt, capabilities);
    protocol::ReservationPool pool(remote_media_mib * 1024U * 1024U);
    RuntimeOwner runtime(graphics, pool);
    VisibleSlice slice;
    ResumeListener resume_listener;
    bool resume_token_sent = false;
    auto bind_media = [&](SessionController& ctrl) {
        if (!graphics) return;
        protocol::FrameSink sink;
        sink.frame = [&](const protocol::Header& header, std::string_view body) {
            return slice.receive(runtime, header.opcode, body);
        };
        ctrl.enable_media(pool, std::move(sink));
    };
    bind_media(*peer);

    UniqueFd adopted_in, adopted_out;
    int io_in = STDIN_FILENO;
    int io_out = STDOUT_FILENO;
    bool input_open = true, output_open = true;
    std::optional<Deadline> final_flush;
    std::optional<Deadline> detach_deadline;

    const auto flush_outgoing = [&] {
        for (int i = 0; i < 16 && output_open && !peer->outgoing().empty(); ++i) {
            std::array<std::string_view, 8> parts{};
            const auto part_count = peer->outgoing_batch(parts.data(), parts.size());
            if (part_count == 0) break;
            std::array<iovec, 8> iov{};
            for (std::size_t p = 0; p < part_count; ++p) {
                iov[p].iov_base = const_cast<char*>(parts[p].data());
                iov[p].iov_len = parts[p].size();
            }
            const auto count = part_count == 1
                ? ::write(io_out, parts[0].data(), parts[0].size())
                : ::writev(io_out, iov.data(), static_cast<int>(part_count));
            if (count > 0) {
                const auto written_at = Clock::now();
                peer->written_batch(static_cast<std::size_t>(count), written_at);
                if (graphics) {
                    slice.advance(runtime, *peer, written_at);
                    peer->schedule_media(written_at);
                }
            } else {
                if (count == 0 || (errno != EAGAIN && errno != EINTR)) {
                    output_open = false;
                    peer->transport_lost(false, Clock::now());
                }
                break;
            }
        }
    };

    for (;;) {
        const auto now = Clock::now();
        if (detach_deadline) {
            if (interrupted || runtime.result() || now >= *detach_deadline) {
                runtime.cancel();
                resume_listener.close();
                break;
            }
            if (auto handover = resume_listener.try_accept()) {
                adopted_in = std::move(handover->in_fd);
                adopted_out = std::move(handover->out_fd);
                io_in = adopted_in.get();
                io_out = adopted_out.get();
                for (int fd : {io_in, io_out}) {
                    const int fl = ::fcntl(fd, F_GETFL);
                    if (fl >= 0) (void)::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
                }
                input_open = output_open = true;
                detach_deadline.reset();
                final_flush.reset();
                slice.reset_for_resume();
                peer = std::make_unique<SessionController>(
                    protocol::Role::Server, now, timing, std::nullopt, capabilities);
                protocol::FrameSink sink;
                sink.frame = [&](const protocol::Header& header, std::string_view body) {
                    return slice.receive(runtime, header.opcode, body);
                };
                if (!peer->adopt_resumed(handover->selection, pool, std::move(sink), now) ||
                    !runtime.capture().trigger_full_resync()) {
                    runtime.cancel();
                    resume_listener.close();
                    break;
                }
                flush_outgoing();
                continue;
            }
            pollfd wait_fds[] = {
                {resume_listener.fd(), POLLIN, 0},
                {runtime.capture().ready_wake_fd(), POLLIN, 0},
            };
            const int r = ::poll(wait_fds, 2, 50);
            if (r > 0 && (wait_fds[1].revents & POLLIN)) runtime.capture().drain_ready_wake();
            continue;
        }

        peer->tick(now);
        if (interrupted && input_open) {
            input_open = false;
            peer->transport_lost(output_open, now);
        }
        // Returning helper hands live stdio FDs to the original persistent server and exits 0.
        if (graphics && peer->resume_request() && peer->selection() && !runtime.started()) {
            const bool handed = handover_resume_session(*peer->resume_request(), *peer->selection(),
                                                        STDIN_FILENO, STDOUT_FILENO);
            if (handed) return 0;
            peer->report_resume_ack(false, 1, now);
            flush_outgoing();
            return 1;
        }

        const bool unexpected_drop = graphics && !interrupted && resume_listener.active() &&
            runtime.started() && !runtime.result() && peer->stage() >= 5 &&
            peer->failure() == SessionFailure::Transport && !peer->stop_request();
        if (unexpected_drop) {
            adopted_in.reset();
            adopted_out.reset();
            detach_deadline = now + std::chrono::seconds(resume_listener.token().keep_alive_seconds);
            continue;
        }

        if (peer->stopping() || peer->ended()) {
            runtime.cancel();
            if (!peer->ended() && !runtime.started()) {
                const auto kind = peer->failure() == SessionFailure::None ? RemoteExitKind::Stopped : RemoteExitKind::Failure;
                peer->report_exit({kind, 0, true}, now);
            }
        } else if (peer->launch() && !runtime.started()) {
            try {
                const auto& selected = *peer->selection();
                const bool allow_lz4 = (selected.enabled & protocol::lz4_capability) != 0;
                const bool allow_zstd = (selected.enabled & protocol::zstd_capability) != 0;
                const bool allow_zstd_delta = (selected.enabled & protocol::zstd_delta_capability) != 0;
                const bool allow_pipelined = (selected.enabled & protocol::pipelined_regions_capability) != 0;
                const bool allow_audio_pb = (selected.enabled & protocol::audio_playback_capability) != 0;
                const bool allow_audio_mic = (selected.enabled & protocol::audio_mic_capability) != 0;
                const bool allow_jpeg = (selected.enabled & protocol::video_jpeg_capability) != 0;
                runtime.start(*peer->launch(), selected.effective, allow_lz4, allow_zstd, allow_zstd_delta,
                              allow_pipelined, allow_audio_pb, allow_audio_mic, allow_jpeg);
            } catch (...) {
                peer->report_error(3, 12, now);
                peer->report_exit({RemoteExitKind::Failure, 0, true}, now);
            }
        }
        publish_progress(runtime, *peer, now);
        if (graphics && !resume_token_sent && peer->stage() >= 5 && !peer->stopping() &&
            peer->selection() && (peer->selection()->enabled & protocol::session_resume_capability)) {
            if (resume_listener.open(300)) {
                (void)peer->send_optional(protocol::Opcode::ResumeToken,
                                          protocol::payload_for(resume_listener.token()));
            }
            resume_token_sent = true;
        }
        if (graphics) {
            slice.advance(runtime, *peer, now);
            peer->schedule_media(now);
        }
        flush_outgoing();
        if (peer->ended()) {
            if (!final_flush) final_flush = now + 500ms;
            if ((!runtime.started() || runtime.result()) &&
                (!output_open || peer->outgoing().empty() || now >= *final_flush)) break;
        }

        pollfd fds[] = {
            {input_open && !peer->ended() ? io_in : -1, POLLIN, 0},
            {output_open && !peer->outgoing().empty() ? io_out : -1, POLLOUT, 0},
            {graphics ? runtime.capture().ready_wake_fd() : -1, POLLIN, 0},
        };
        const auto ready = ::poll(fds, 3, 20);
        if (ready < 0 && errno != EINTR) {
            input_open = output_open = false;
            peer->transport_lost(false, Clock::now());
        }
        if (fds[2].revents & POLLIN) runtime.capture().drain_ready_wake();
        if (fds[0].revents) {
            for (int i = 0; i < 16 && input_open && !peer->ended(); ++i) {
                char bytes[65536];
                const auto count = ::read(io_in, bytes, sizeof(bytes));
                if (count > 0) peer->receive({bytes, static_cast<std::size_t>(count)}, Clock::now());
                else {
                    if (count == 0 || (errno != EAGAIN && errno != EINTR)) {
                        input_open = false;
                        peer->transport_lost(output_open, Clock::now());
                    }
                    break;
                }
            }
        }
        if (fds[1].revents) flush_outgoing();
    }

    resume_listener.close();
    const auto* result = runtime.result();
    return result && result->exit.cleanup_complete && result->exit.kind != RemoteExitKind::Failure &&
           peer->failure() == SessionFailure::None ? 0 : 1;
}

}  // namespace xgshell::server
