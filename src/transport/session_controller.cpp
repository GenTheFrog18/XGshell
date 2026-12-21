#include "xgshell/transport/session_controller.hpp"

#include "common/posix_utils.hpp"
#include "protocol/bytes.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <utility>

namespace xgshell::transport {
namespace {

using common::fill_random;
using namespace protocol;
constexpr std::size_t control_bytes = 512 * 1024;
constexpr std::size_t control_frames = 256;
constexpr std::size_t critical_bytes = 128 * 1024;
constexpr std::size_t critical_frames = 32;

bool critical_control(Opcode opcode) {
    switch (opcode) {
    case Opcode::Hello: case Opcode::Select: case Opcode::HelloAck: case Opcode::Launch:
    case Opcode::Ping: case Opcode::Pong: case Opcode::Error: case Opcode::Stop: case Opcode::Exit:
    case Opcode::Admit: case Opcode::Reject: case Opcode::End:
    case Opcode::Cancel: case Opcode::Abort: case Opcode::CreditReturn: case Opcode::Settled:
    case Opcode::SourceInvalidate: case Opcode::WindowDestroy:
        return true;
    default:
        return false;
    }
}

bool needs_publication(Opcode pending, Opcode received) {
    return (pending == Opcode::Hello && received == Opcode::Select) ||
           (pending == Opcode::Select && received == Opcode::HelloAck) ||
           (pending == Opcode::HelloAck && received == Opcode::Launch) ||
           (pending == Opcode::Launch && received == Opcode::Stage);
}

bool start_valid(const SessionTiming& t) {
    return t.bootstrap.count() > 0 && t.ssh_start.count() > 0 && t.display_start.count() > 0 &&
           t.first_content.count() > 0 && t.ping_interval.count() > 0 && t.pong_deadline.count() > 0 &&
           t.grace.count() > 0 && t.shutdown.count() > 0;
}

std::uint16_t protocol_code(WireError error) {
    switch (error) {
    case WireError::VersionMismatch: return 2;
    case WireError::IncompatibleCapabilities:
    case WireError::InvalidProfile: return 3;
    case WireError::InvalidState: return 4;
    default: return 1;
    }
}

}  // namespace

SessionController::SessionController(Role role, Deadline now, SessionTiming timing,
                                     std::optional<LaunchRequest> launch, Hello capabilities)
    : role_(role), timing_(timing), codec_(role, capabilities), launch_(std::move(launch)),
      bootstrap_due_(now + timing.bootstrap) {
    if (!start_valid(timing_) || (role_ == Role::Client && !launch_.has_value())) {
        fail(SessionFailure::Local, false, now);
        return;
    }
    if (role_ == Role::Client) {
        if (!timing_.wait_forever) startup_due_ = now + timing_.ssh_start;
    } else {
        std::string frame;
        const auto error = codec_.send_hello(frame);
        if (!queue(Opcode::Hello, std::move(frame), error)) fail(SessionFailure::Bootstrap, false, now);
    }
}

bool SessionController::queue(Opcode opcode, std::string frame, WireError error, std::uint64_t release) {
    const bool critical = critical_control(opcode);
    const auto frames = critical ? control_frames : control_frames - critical_frames;
    const auto bytes = critical ? control_bytes : control_bytes - critical_bytes;
    // Reserve room for essential frames without reordering anything already queued.
    if (error != WireError::None || output_.size() >= frames || queued_bytes_ > bytes ||
        frame.size() > bytes - queued_bytes_) return false;
    queued_bytes_ += frame.size();
    output_.push_back({opcode, std::move(frame), 0, release});
    return true;
}

bool SessionController::send(Opcode opcode, std::string_view payload) {
    std::string frame;
    const auto error = codec_.send(opcode, payload, frame, true);
    return queue(opcode, std::move(frame), error);
}

std::string_view SessionController::outgoing() const {
    if (!selected_media_.empty()) return selected_media_;
    if (output_.empty()) return {};
    const auto& item = output_.front();
    return std::string_view(item.frame).substr(item.written);
}

std::size_t SessionController::outgoing_batch(std::string_view* parts, std::size_t max_parts) const {
    if (!parts || max_parts == 0) return 0;
    if (!selected_media_.empty()) {
        parts[0] = selected_media_;
        return 1;
    }
    std::size_t count = 0;
    std::size_t total = 0;
    for (const auto& item : output_) {
        if (count >= max_parts) break;
        const auto view = std::string_view(item.frame).substr(item.written);
        if (count > 0 && total + view.size() > 65536) break;
        parts[count++] = view;
        total += view.size();
        if (item.opcode == Opcode::Hello || item.opcode == Opcode::Select ||
            item.opcode == Opcode::HelloAck || item.opcode == Opcode::Launch) break;
    }
    return count;
}

void SessionController::written_batch(std::size_t bytes, Deadline now) {
    while (bytes > 0) {
        const auto next = outgoing();
        if (next.empty()) {
            fail(SessionFailure::Local, false, now);
            return;
        }
        const auto step = std::min(bytes, next.size());
        written(step, now);
        bytes -= step;
    }
}

void SessionController::written(std::size_t bytes, Deadline now) {
    if (bytes == 0) return;
    if (bytes > outgoing().size()) {
        fail(SessionFailure::Local, false, now);
        return;
    }
    traffic_.sent += bytes;
    if (!selected_media_.empty()) {
        selected_media_.remove_prefix(bytes);
        if (selected_media_.empty() && codec_.chunk_written() != WireError::None) media_failure(10, now);
        return;
    }
    auto& item = output_.front();
    item.written += bytes;
    if (item.written != item.frame.size()) return;
    const auto opcode = item.opcode;
    const auto release = item.release_on_write;
    queued_bytes_ -= item.frame.size();
    output_.pop_front();
    if (release && codec_.transfers()->release_object(release) != WireError::None) media_failure(10, now);
    if (opcode == Opcode::HelloAck) arm_peer(now);
    if (opcode == Opcode::Ping && challenge_) challenge_->published = true;
    if (opcode == Opcode::Launch) {
        launch_written_ = true;
        last_request_ = launch_->request;
        if (!timing_.wait_forever) startup_due_ = now + timing_.display_start;
    }
}

void SessionController::arm_peer(Deadline now) {
    ping_due_ = now + timing_.ping_interval;
}

void SessionController::after_input(Deadline now) {
    std::string frame;
    if (role_ == Role::Client && codec_.phase() == SessionPhase::Selection) {
        const auto error = codec_.send_selection(frame);
        if (!queue(Opcode::Select, std::move(frame), error)) fail(SessionFailure::Bootstrap, true, now);
    } else if (role_ == Role::Server && codec_.phase() == SessionPhase::Confirmation) {
        const auto error = codec_.send_ack(frame);
        if (!queue(Opcode::HelloAck, std::move(frame), error) ||
            (media_pool_ && codec_.enable_transfers(*media_pool_) != WireError::None)) {
            fail(SessionFailure::Bootstrap, true, now);
        }
    } else if (role_ == Role::Client && codec_.phase() == SessionPhase::Negotiated) {
        arm_peer(now);
        if (media_pool_ && codec_.enable_transfers(*media_pool_) != WireError::None) {
            fail(SessionFailure::Bootstrap, true, now);
            return;
        }
        if (resume_client_ && resume_req_) {
            if (!send(Opcode::ResumeRequest, payload_for(*resume_req_))) fail(SessionFailure::Bootstrap, true, now);
        } else if (!send(Opcode::Launch, payload_for(*launch_))) {
            fail(SessionFailure::Bootstrap, true, now);
        }
    }
}

void SessionController::receive(std::string_view bytes, Deadline now) {
    traffic_.received += bytes.size();
    tick(now);
    if (ended_) return;
    FrameSink sink;
    sink.header = [&](const Header& header) {
        // Reject peer ACK/LAUNCH if its required outgoing frame has not finished writing yet.
        for (const auto& pending : output_) {
            if (needs_publication(pending.opcode, header.opcode)) return WireError::InvalidState;
        }
        return WireError::None;
    };
    sink.frame = [&](const Header& header, std::string_view payload) {
        const auto status = handle(header, payload, now);
        return status == WireError::None && media_sink_.frame ? media_sink_.frame(header, payload) : status;
    };
    sink.begin_chunk = media_sink_.begin_chunk;
    sink.chunk_data = media_sink_.chunk_data;
    if (const auto error = codec_.receive(bytes, sink); error != WireError::None) {
        fail(SessionFailure::Protocol, true, now, protocol_code(error));
        return;
    }
    if (!stopping() && !ended_) after_input(now);
}

WireError SessionController::handle(const Header& header, std::string_view payload, Deadline now) {
    Reader reader(payload);
    switch (header.opcode) {
    case Opcode::Launch: {
        LaunchRequest request;
        const auto error = parse_launch(payload, codec_.selection()->effective, request);
        if (error == WireError::None) {
            launch_ = std::move(request);
            launch_written_ = true;
            last_request_ = launch_->request;
        }
        return error;
    }
    case Opcode::ResumeRequest: {
        auto parsed = parse_resume_request(payload);
        if (!parsed) return parsed.error();
        resume_req_ = *parsed;
        launch_written_ = true;
        last_request_ = 1;
        return WireError::None;
    }
    case Opcode::ResumeAck: {
        const auto ok = reader.u8();
        reader.u8();
        reader.u16();
        if (ok == 1) {
            resumed_ = true;
            stage_ = 5;
            first_content_ = true;
            (void)codec_.first_content_accepted();
            startup_due_.reset();
        } else {
            fail(SessionFailure::Transport, false, now);
        }
        break;
    }
    case Opcode::Stage: {
        reader.u64();
        stage_ = reader.u16();
        if (stage_ == 5 && !timing_.wait_forever) startup_due_ = now + timing_.first_content;
        break;
    }
    case Opcode::Ping: {
        const auto serial = reader.u64();
        if (serial > peer_serial_) {
            peer_serial_ = serial;
            if (!send(Opcode::Pong, payload)) return WireError::InvalidState;
        }
        break;
    }
    case Opcode::Pong: {
        const auto serial = reader.u64(), nonce = reader.u64();
        if (challenge_ && challenge_->published && serial == challenge_->id &&
            nonce == challenge_->nonce && now < challenge_->due) {
            // Measure full round trip only on a timely reply matching the active nonce.
            traffic_.last_round_trip = now - (challenge_->due - timing_.pong_deadline);
            ++traffic_.replies;
            challenge_.reset();
            ping_due_ = now + timing_.ping_interval;
        }
        break;
    }
    case Opcode::Stop:
        stop_request_ = reader.u64();
        if (stop_request_ <= last_request_) return WireError::InvalidState;
        last_request_ = stop_request_;
        arm_stop(now);
        break;
    case Opcode::Error:
        peer_error_ = PeerError{reader.u64(), reader.u16(), reader.u16()};
        if (failure_ == SessionFailure::None) failure_ = SessionFailure::Remote;
        arm_stop(now);
        if (codec_.phase() == SessionPhase::Ended) ended_ = true;
        break;
    case Opcode::Exit: {
        reader.u64();
        const auto kind = static_cast<RemoteExitKind>(reader.u16());
        const auto status = static_cast<int>(reader.i32());
        exit_ = RemoteExit{kind, status, reader.u8() == 0};
        if (failure_ == SessionFailure::None &&
            ((!first_content_ && !stop_due_) || !exit_->cleanup_complete || kind == RemoteExitKind::Failure)) {
            failure_ = SessionFailure::Remote;
        }
        ended_ = true;
        output_.clear();
        queued_bytes_ = 0;
        break;
    }
    case Opcode::ManagedCount:
        reader.u64();
        count_windows(reader.u32(), now);
        break;
    case Opcode::Input:
    case Opcode::RefreshRequest:
    case Opcode::WindowRequest: {
        const auto request = reader.u64();
        if (!media_sink_.frame || request <= last_request_) return WireError::InvalidState;
        last_request_ = request;
        break;
    }
    case Opcode::ResyncRequired:
        if (!media_sink_.frame) return WireError::InvalidState;
        break;

    default:
        break;
    }
    return WireError::None;
}

void SessionController::tick(Deadline now) {
    if (ended_) return;
    if (stop_due_ && now >= *stop_due_) {
        if (failure_ == SessionFailure::None) failure_ = SessionFailure::ShutdownTimeout;
        ended_ = true;
        return;
    }
    if (failure_ != SessionFailure::None) return;
    if (!stop_due_ && !launch_written_ && now >= bootstrap_due_) {
        fail(SessionFailure::Bootstrap, true, now);
        return;
    }
    if (challenge_ && now >= challenge_->due) {
        ++traffic_.timeouts;
        fail(SessionFailure::PeerTimeout, true, now);
        return;
    }
    if (startup_due_ && now >= *startup_due_) {
        const auto reason = !launch_written_ ? SessionFailure::Bootstrap
            : stage_ < 5 ? SessionFailure::DisplayTimeout : SessionFailure::FirstContentTimeout;
        fail(reason, true, now);
        return;
    }
    if (grace_due_ && now >= *grace_due_) request_stop(1, now);
    if (ping_due_ && now >= *ping_due_ && !challenge_) {
        std::array<std::uint8_t, sizeof(std::uint64_t)> random_bytes{};
        std::uint64_t nonce = 0;
        for (int tries = 0; tries < 4 && !nonce; ++tries) {
            if (!fill_random(random_bytes)) break;
            std::memcpy(&nonce, random_bytes.data(), sizeof(nonce));
        }
        if (serial_ == std::numeric_limits<std::uint64_t>::max() || !nonce) {
            fail(SessionFailure::Resource, true, now);
            return;
        }
        // Start peer timeout at scheduling time so local pipe backpressure never stretches it.
        ++traffic_.challenges;
        challenge_ = Challenge{++serial_, nonce, now + timing_.pong_deadline};
        std::string payload;
        append(payload, serial_);
        append(payload, nonce);
        if (!send(Opcode::Ping, payload)) fail(SessionFailure::Resource, true, now);
    }
}

void SessionController::arm_stop(Deadline now) {
    if (!stop_due_) stop_due_ = now + timing_.shutdown;
    startup_due_.reset();
    grace_due_.reset();
}

void SessionController::fail(SessionFailure reason, bool can_report, Deadline now, std::uint16_t wire_code) {
    if (failure_ != SessionFailure::None) return;
    failure_ = reason;
    arm_stop(now);
    if (can_report) {
        if (!wire_code) {
            switch (reason) {
            case SessionFailure::Protocol: wire_code = 1; break;
            case SessionFailure::Transport: wire_code = 8; break;
            case SessionFailure::Resource: wire_code = 5; break;
            case SessionFailure::Local: wire_code = 12; break;
            default: wire_code = 9; break;
            }
        }
        report_error(static_cast<std::uint16_t>(stage_ ? stage_ : 1), wire_code, now);
    }
    if (role_ == Role::Client || !launch_) ended_ = true;
}

void SessionController::transport_lost(bool can_report, Deadline now) {
    const auto wire = codec_.finish();
    fail(wire == WireError::Truncated ? SessionFailure::Protocol : SessionFailure::Transport,
         can_report, now);
    if (!can_report) {
        selected_media_ = {};
        output_.clear();
        queued_bytes_ = 0;
    }
    if (role_ == Role::Client || !launch_) ended_ = true;
}

void SessionController::enable_media(protocol::ReservationPool pool, protocol::FrameSink sink) {
    media_pool_ = std::move(pool);
    media_sink_ = std::move(sink);
}

bool SessionController::publish(Opcode opcode, std::string_view payload, Deadline now) {
    if (send(opcode, payload)) return true;
    media_failure(5, now);
    return false;
}

bool SessionController::offer(std::string_view descriptor, Reservation charge, std::string bytes, Deadline now) {
    std::string frame;
    const auto error = codec_.send_offer(descriptor, std::move(charge), std::move(bytes), frame);
    if (!queue(Opcode::Offer, std::move(frame), error)) {
        media_failure(5, now);
        return false;
    }
    // Coalesce Offer+Chunk+End for single-chunk fast-push updates into one pipe write.
    if (role_ == Role::Server && selected_media_.empty() && transfers() && selection()) {
        const auto id = Reader(descriptor).u64();
        const auto* desc = transfers()->descriptor(id);
        const auto progress = transfers()->progress(id);
        const auto max_frames = control_frames - critical_frames;
        const auto max_bytes = control_bytes - critical_bytes;
        if (desc && progress && progress->admitted && !progress->barrier &&
            desc->encoded <= selection()->effective.chunk && output_.size() + 2 <= max_frames &&
            queued_bytes_ <= max_bytes && desc->encoded + 128 <= max_bytes - queued_bytes_) {
            std::string chunk_frame;
            if (codec_.take_chunk(id, chunk_frame) == WireError::None) {
                if (!queue(Opcode::Chunk, std::move(chunk_frame), WireError::None) ||
                    !media_control({Opcode::End, id, desc->encoded}, now)) {
                    media_failure(10, now);
                    return false;
                }
            }
        }
    }
    return true;
}

bool SessionController::media_control(const MediaControl& control, Deadline now) {
    std::string frame;
    const auto error = codec_.send_transfer(control, frame);
    const auto release = role_ == Role::Server && (control.opcode == Opcode::End || control.opcode == Opcode::Abort)
        ? control.id : 0;
    if (queue(control.opcode, std::move(frame), error, release)) return true;
    media_failure(10, now);
    return false;
}

bool SessionController::schedule_media(Deadline now) {
    // Control frames keep queue order while an active chunk finishes without interleaving.
    if (!outgoing().empty() || stopping() || ended_ || !transfers()) return false;
    const auto chunk = transfers()->next_ready_chunk(last_media_turn_);
    if (!chunk || !select_media(chunk->transfer, now)) return false;
    last_media_turn_ = chunk->transfer;
    return true;
}

bool SessionController::select_media(std::uint64_t id, Deadline now) {
    if (!outgoing().empty() || stopping() || !transfers() || !transfers()->next_chunk(id)) return false;
    if (codec_.select_chunk(id, selected_media_) == WireError::None) return true;
    media_failure(10, now);
    return false;
}

void SessionController::media_failure(std::uint16_t code, Deadline now) {
    fail(SessionFailure::Protocol, true, now, code);
    // End with best-effort ERROR when media cannot settle cleanly so runtime cleans up locally.
    ended_ = true;
}

bool SessionController::request(protocol::Opcode opcode, std::string_view body) {
    if (role_ != Role::Client || (opcode != Opcode::WindowRequest && opcode != Opcode::Input &&
        opcode != Opcode::RefreshRequest)) return false;
    if (!started() || stopping() || ended_ || last_request_ == std::numeric_limits<std::uint64_t>::max()) return false;
    std::string bytes;
    append(bytes, last_request_ + 1);
    bytes.append(body);
    if (!send(opcode, bytes)) return false;
    ++last_request_;
    return true;
}

bool SessionController::send_optional(protocol::Opcode opcode, std::string_view payload) {
    if (stopping() || ended_) return false;
    return send(opcode, payload);
}

bool SessionController::send_resume_request(const protocol::ParsedResumeRequest& req) {
    if (role_ != Role::Client || ended_) return false;
    resume_req_ = req;
    resume_client_ = true;
    return true;
}

bool SessionController::report_resume_ack(bool ok, std::uint16_t code, Deadline now) {
    if (role_ != Role::Server || ended_) return false;
    std::string payload;
    append(payload, static_cast<std::uint8_t>(ok ? 1 : 0));
    append(payload, std::uint8_t{0});
    append(payload, code);
    if (!send(Opcode::ResumeAck, payload)) {
        fail(SessionFailure::Resource, true, now);
        return false;
    }
    if (ok) {
        stage_ = 5;
        resumed_ = true;
    } else {
        ended_ = true;
    }
    return true;
}

bool SessionController::adopt_resumed(const protocol::Selection& selected,
                                      protocol::ReservationPool pool,
                                      protocol::FrameSink sink, Deadline now) {
    if (role_ != Role::Server) return false;
    output_.clear();
    queued_bytes_ = 0;
    selected_media_ = {};
    media_pool_ = pool;
    media_sink_ = std::move(sink);
    if (codec_.adopt_resumed(selected, std::move(pool)) != WireError::None) return false;
    launch_written_ = true;
    last_request_ = 1;
    stage_ = 5;
    resumed_ = true;
    arm_peer(now);
    return report_resume_ack(true, 0, now);
}

bool SessionController::report_stage(unsigned stage, Deadline now) {
    if (role_ != Role::Server || !launch_ || stopping() || ended_ || stage < 3 || stage > 5) return false;
    std::string payload;
    append(payload, launch_->request);
    append(payload, static_cast<std::uint16_t>(stage));
    append(payload, std::uint16_t{0});
    if (!send(Opcode::Stage, payload)) {
        fail(SessionFailure::Resource, true, now);
        return false;
    }
    stage_ = stage;
    return true;
}

bool SessionController::first_content_accepted(Deadline now) {
    tick(now);
    if (role_ != Role::Client || stage_ != 5 || stopping() || ended_ || first_content_ ||
        !codec_.first_content_accepted()) return false;
    first_content_ = true;
    startup_due_.reset();
    return true;
}

void SessionController::count_windows(unsigned count, Deadline now) {
    if (count != 0) {
        positive_count_ = true;
        grace_due_.reset();
    } else if (positive_count_ && first_content_ && !grace_due_ && !stopping()) {
        grace_due_ = now + timing_.grace;
    }
}

bool SessionController::request_stop(unsigned reason, Deadline now) {
    if (role_ != Role::Client || ended_ || stopping() || reason == 0 || reason > 4) return false;
    if (!launch_written_) {
        arm_stop(now);
        output_.clear();
        queued_bytes_ = 0;
        ended_ = true;
        return true;
    }
    if (last_request_ == std::numeric_limits<std::uint64_t>::max()) return false;
    std::string payload;
    append(payload, last_request_ + 1);
    append(payload, static_cast<std::uint16_t>(reason));
    append(payload, std::uint16_t{0});
    if (!send(Opcode::Stop, payload)) {
        fail(SessionFailure::Local, true, now);
        return false;
    }
    stop_request_ = ++last_request_;
    arm_stop(now);
    return true;
}

void SessionController::report_error(std::uint16_t stage, std::uint16_t code, Deadline now) {
    if (ended_ || codec_.phase() == SessionPhase::Ended) return;
    std::string payload;
    append(payload, launch_written_ ? launch_->request : 0);
    append(payload, stage);
    append(payload, code);
    append(payload, std::uint16_t{0});
    send(Opcode::Error, payload);
    arm_stop(now);
}

void SessionController::report_exit(RemoteExit result, Deadline now) {
    if (role_ != Role::Server || ended_) return;
    std::string payload;
    append(payload, stop_request_);
    append(payload, static_cast<std::uint16_t>(result.kind));
    append(payload, static_cast<std::uint32_t>(result.result));
    append(payload, static_cast<std::uint8_t>(result.cleanup_complete ? 0 : 1));
    append(payload, std::uint8_t{0});
    if (!send(Opcode::Exit, payload) && failure_ == SessionFailure::None) failure_ = SessionFailure::Local;
    arm_stop(now);
    ended_ = true;
}

void advance_client(SshChannel& channel, SessionController& controller, Deadline now) {
    controller.tick(now);
    char data[65536];
    // Drain up to 16 socket chunks per turn so throughput is never capped by loop cadence.
    for (int i = 0; i < 16 && !controller.ended(); ++i) {
        std::size_t got = 0;
        const auto in = channel.read_into(data, sizeof(data), got);
        if (in.status == SshStatus::Ok) {
            controller.receive(std::string_view(data, got), now);
        } else {
            if (in.status != SshStatus::WouldBlock) {
                controller.transport_lost(in.status == SshStatus::Eof, now);
            }
            break;
        }
    }
    for (int i = 0; i < 16; ++i) {
        std::array<std::string_view, 8> parts{};
        const auto count = controller.outgoing_batch(parts.data(), parts.size());
        if (count == 0) break;
        std::size_t wrote = 0;
        const auto out = channel.write_batch_ready(parts.data(), count, wrote);
        if (out.status == SshStatus::Ok) {
            controller.written_batch(wrote, now);
        } else {
            if (out.status != SshStatus::WouldBlock) controller.transport_lost(false, now);
            break;
        }
    }
    if (controller.ended() && !controller.local_cleanup_) {
        controller.local_cleanup_ = channel.stop().status == SshStatus::Ok;
        if (!*controller.local_cleanup_ && controller.failure_ == SessionFailure::None) {
            controller.failure_ = SessionFailure::Cleanup;
        }
        controller.output_.clear();
        controller.queued_bytes_ = 0;
    }
}

}  // namespace xgshell::transport
