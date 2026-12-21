#include "xgshell/protocol/session_codec.hpp"
#include "bytes.hpp"

#include <utility>

namespace xgshell::protocol {
namespace {

Role peer(Role role) { return role == Role::Client ? Role::Server : Role::Client; }

bool ordinary_control(Opcode opcode) {
    switch (opcode) {
    case Opcode::WindowRequest:
    case Opcode::RefreshRequest:
    case Opcode::Input:
        return true;
    default:
        return false;
    }
}

bool drain_control(Opcode opcode) {
    switch (opcode) {
    case Opcode::Admit: // May already be in flight when STOP crosses the stream.
    case Opcode::Reject:
    case Opcode::Chunk:
    case Opcode::End:
    case Opcode::Cancel:
    case Opcode::Abort:
    case Opcode::CreditReturn:
    case Opcode::Settled:
        return true;
    default:
        return false;
    }
}

bool optional_drain(Opcode opcode) {
    switch (opcode) {
    case Opcode::AudioConfig:
    case Opcode::AudioFrame:
    case Opcode::ResumeToken:
    case Opcode::QualityConfig:
        return true;
    default:
        return false;
    }
}

}  // namespace

SessionCodec::SessionCodec(Role local, Hello capabilities, std::optional<Profile> preferred)
    : local_(local), capabilities_(capabilities), preferred_(preferred),
      reader_(peer(local), capabilities.ceiling) {}

WireError SessionCodec::send_hello(std::string& frame) {
    return emit(Opcode::Hello, payload_for(capabilities_), frame);
}

WireError SessionCodec::send_selection(std::string& frame) {
    if (local_ != Role::Client || phase_ != SessionPhase::Selection || !server_) {
        return WireError::InvalidState;
    }
    auto effective = minimum_profile(capabilities_.ceiling, server_->ceiling);
    if (preferred_) {
        if (!valid_profile(*preferred_)) return WireError::InvalidProfile;
        effective = minimum_profile(effective, *preferred_);
    }
    const auto enabled = core_capabilities |
                         (capabilities_.supported & server_->supported & optional_capabilities);
    return emit(Opcode::Select, payload_for(Selection{capabilities_, enabled, effective}), frame);
}

WireError SessionCodec::send_ack(std::string& frame) {
    if (local_ != Role::Server || phase_ != SessionPhase::Confirmation || !selection_) {
        return WireError::InvalidState;
    }
    return emit(Opcode::HelloAck,
                payload_for(Acknowledgment{selection_->enabled, selection_->effective}), frame);
}

WireError SessionCodec::allow(Opcode opcode, Role sender) const {
    const auto invalid = WireError::InvalidState;
    switch (phase_) {
    case SessionPhase::Intro:
        return sender == Role::Server && (opcode == Opcode::Hello || opcode == Opcode::Error)
            ? WireError::None : invalid;
    case SessionPhase::Selection:
        return opcode == Opcode::Error || (sender == Role::Client && opcode == Opcode::Select)
            ? WireError::None : invalid;
    case SessionPhase::Confirmation:
        return opcode == Opcode::Error || (sender == Role::Server && opcode == Opcode::HelloAck)
            ? WireError::None : invalid;
    case SessionPhase::Ended:
        return invalid;
    default:
        break;
    }

    if (opcode == Opcode::Error || opcode == Opcode::Ping || opcode == Opcode::Pong) return WireError::None;
    if (phase_ == SessionPhase::Negotiated) {
        const bool resume_ok = opcode == Opcode::ResumeRequest && selection_ &&
            (selection_->enabled & session_resume_capability);
        return sender == Role::Client && (opcode == Opcode::Launch || opcode == Opcode::Stop || resume_ok)
            ? WireError::None : invalid;
    }
    if (phase_ == SessionPhase::Stopping) {
        // Drain or reject peer frames already in flight when STOP crosses the wire.
        if (local_ == Role::Client && sender == Role::Server && transfers_ &&
            (opcode == Opcode::Offer || opcode == Opcode::Stage || opcode == Opcode::WindowCreate ||
             opcode == Opcode::WindowGeometry || opcode == Opcode::WindowDestroy ||
             opcode == Opcode::SourceInvalidate || opcode == Opcode::ManagedCount || opcode == Opcode::WindowMeta ||
             opcode == Opcode::InputResult || opcode == Opcode::CursorState || opcode == Opcode::RequestState)) {
            return WireError::None;
        }
        return opcode == Opcode::Exit || drain_control(opcode) || optional_drain(opcode) ? WireError::None : invalid;
    }
    if (opcode == Opcode::Hello || opcode == Opcode::Select || opcode == Opcode::HelloAck ||
        opcode == Opcode::Launch || opcode == Opcode::ResumeRequest) return invalid;
    if (opcode == Opcode::Stage || opcode == Opcode::Stop || opcode == Opcode::Exit ||
        opcode == Opcode::ResumeAck) return WireError::None;
    if (opcode == Opcode::QualityConfig || opcode == Opcode::AudioConfig) return WireError::None;
    if (stage_ < 4) return invalid;

    // Media flows before the first frame commits, while user input waits for local GUI display.
    if (ordinary_control(opcode) &&
        (stage_ < 5 || (local_ == Role::Client && sender == local_ && !local_content_accepted_))) {
        return invalid;
    }
    return WireError::None;
}

WireError SessionCodec::apply(Opcode opcode, std::string_view payload) {
    switch (opcode) {
    case Opcode::Hello: {
        Hello offered;
        if (const auto error = parse_hello(payload, offered); error != WireError::None) return error;
        if (offered.mandatory & ~capabilities_.supported) return WireError::IncompatibleCapabilities;
        server_ = offered;
        phase_ = SessionPhase::Selection;
        return WireError::None;
    }
    case Opcode::Select: {
        Selection selected;
        if (const auto error = parse_selection(payload, selected); error != WireError::None) return error;
        if ((selected.enabled & ~server_->supported) || (server_->mandatory & ~selected.enabled)) {
            return WireError::IncompatibleCapabilities;
        }
        if (!profile_at_most(selected.effective, server_->ceiling) ||
            !profile_at_most(selected.effective, capabilities_.ceiling)) return WireError::InvalidProfile;
        selection_ = selected;
        phase_ = SessionPhase::Confirmation;
        return WireError::None;
    }
    case Opcode::HelloAck: {
        Acknowledgment ack;
        if (const auto error = parse_ack(payload, ack); error != WireError::None) return error;
        if (ack.enabled != selection_->enabled) return WireError::IncompatibleCapabilities;
        if (!same_profile(ack.effective, selection_->effective)) return WireError::InvalidProfile;
        reader_.negotiated(ack.effective, ack.enabled);
        phase_ = SessionPhase::Negotiated;
        return WireError::None;
    }
    default:
        break;
    }

    Reader reader(payload);
    switch (opcode) {
    case Opcode::Launch:
        launch_request_ = reader.u64();
        reader.u8();
        launch_flags_ = reader.u8();
        phase_ = SessionPhase::Launching;
        break;
    case Opcode::ResumeRequest:
        launch_request_ = 1;
        phase_ = SessionPhase::Launching;
        break;
    case Opcode::ResumeAck: {
        const auto ok = reader.u8();
        if (ok == 1) stage_ = 5;
        else phase_ = SessionPhase::Ended;
        break;
    }
    case Opcode::Stage: {
        const auto request = reader.u64();
        const auto stage = reader.u16();
        if (request != launch_request_ || stage != stage_ + 1) return WireError::InvalidState;
        stage_ = stage;
        break;
    }
    case Opcode::Stop: {
        const auto request = reader.u64();
        if (request <= launch_request_) return WireError::InvalidState;
        stop_request_ = request;
        phase_ = SessionPhase::Stopping;
        break;
    }
    case Opcode::Error:
        phase_ = selection_ && phase_ != SessionPhase::Confirmation
            ? SessionPhase::Stopping : SessionPhase::Ended;
        break;
    case Opcode::Exit: {
        const auto request = reader.u64();
        if (request != stop_request_) return WireError::InvalidState;
        if (transfers_ && transfers_->has_active()) return WireError::TransferState;
        phase_ = SessionPhase::Ended;
        break;
    }
    case Opcode::Diagnostic:
        if (reader.u8() == 1 && !(launch_flags_ & 2)) return WireError::InvalidState;
        break;
    case Opcode::AppOutput:
        if (!(launch_flags_ & 1)) return WireError::InvalidState;
        break;
    default:
        break;
    }
    return WireError::None;
}

WireError SessionCodec::send(Opcode opcode, std::string_view payload, std::string& frame, bool queued) {
    if (opcode == Opcode::Hello || opcode == Opcode::Select || opcode == Opcode::HelloAck) {
        return WireError::InvalidState;
    }
    if (opcode == Opcode::Offer || drain_control(opcode)) return WireError::MediaNotAdmitted;
    return emit(opcode, payload, frame, {}, queued);
}

WireError SessionCodec::enable_transfers(ReservationPool pool) {
    if (transfers_ || (phase_ != SessionPhase::Negotiated && phase_ != SessionPhase::Launching)) {
        return WireError::InvalidState;
    }
    auto ledger = std::make_unique<TransferLedger>(local_, selection_->effective, selection_->enabled,
                                                   std::move(pool));
    if (!ledger->ready()) return WireError::TransferResource;
    transfers_ = std::move(ledger);
    return WireError::None;
}

WireError SessionCodec::adopt_resumed(const Selection& selected, ReservationPool pool) {
    if (local_ != Role::Server) return WireError::InvalidState;
    server_ = capabilities_;
    selection_ = selected;
    reader_.negotiated(selected.effective, selected.enabled);
    phase_ = SessionPhase::Launching;
    stage_ = 5;
    launch_request_ = 1;
    transfers_.reset();
    return enable_transfers(std::move(pool));
}

WireError SessionCodec::send_offer(std::string_view descriptor, Reservation object, std::string bytes,
                                   std::string& frame) {
    if (!transfers_) return WireError::MediaNotAdmitted;
    return emit(Opcode::Offer, descriptor, frame, [&] {
        return transfers_->offer(descriptor, std::move(object), std::move(bytes));
    });
}

WireError SessionCodec::send_transfer(const MediaControl& message, std::string& frame) {
    if (!transfers_) return WireError::MediaNotAdmitted;
    if (!drain_control(message.opcode) || message.opcode == Opcode::Chunk) return WireError::InvalidState;
    return emit(message.opcode, payload_for(message), frame, [&] { return transfers_->control(message); });
}

WireError SessionCodec::select_chunk(std::uint64_t id, std::string_view& frame) {
    if (!transfers_ || local_ != Role::Server) return WireError::MediaNotAdmitted;
    if (eof_ || reader_.error() != WireError::None) return eof_ ? WireError::InvalidState : reader_.error();
    if (phase_ == SessionPhase::Stopping || !selected_frame_.empty()) return WireError::InvalidState;
    if (const auto error = allow(Opcode::Chunk, local_); error != WireError::None) return error;
    const auto chunk = transfers_->next_chunk(id);
    if (!chunk) return WireError::MediaNotAdmitted;
    if (const auto error = transfers_->begin_chunk(*chunk); error != WireError::None) return error;
    const std::uint32_t payload_size = chunk_prefix_size + chunk->bytes;
    selected_frame_.clear();
    selected_frame_.reserve(header_size + selection_->effective.chunk + chunk_prefix_size);
    selected_frame_.append("XGSH", 4);
    append(selected_frame_, std::uint16_t{1});
    append(selected_frame_, static_cast<std::uint16_t>(Opcode::Chunk));
    append(selected_frame_, std::uint32_t{0});
    append(selected_frame_, payload_size);
    append(selected_frame_, chunk->transfer);
    append(selected_frame_, chunk->offset);
    selected_frame_.append(transfers_->active_.at(id).encoded, chunk->offset, chunk->bytes);
    frame = selected_frame_;
    return WireError::None;
}

WireError SessionCodec::take_chunk(std::uint64_t id, std::string& frame) {
    if (!transfers_ || local_ != Role::Server) return WireError::MediaNotAdmitted;
    if (eof_ || reader_.error() != WireError::None) return eof_ ? WireError::InvalidState : reader_.error();
    if (phase_ == SessionPhase::Stopping || !selected_frame_.empty()) return WireError::InvalidState;
    if (const auto error = allow(Opcode::Chunk, local_); error != WireError::None) return error;
    const auto chunk = transfers_->next_chunk(id);
    if (!chunk) return WireError::MediaNotAdmitted;
    if (const auto error = transfers_->begin_chunk(*chunk); error != WireError::None) return error;
    const std::uint32_t payload_size = chunk_prefix_size + chunk->bytes;
    frame.clear();
    frame.reserve(header_size + payload_size);
    frame.append("XGSH", 4);
    append(frame, std::uint16_t{1});
    append(frame, static_cast<std::uint16_t>(Opcode::Chunk));
    append(frame, std::uint32_t{0});
    append(frame, payload_size);
    append(frame, chunk->transfer);
    append(frame, chunk->offset);
    frame.append(transfers_->active_.at(id).encoded, chunk->offset, chunk->bytes);
    return transfers_->complete_chunk();
}

WireError SessionCodec::chunk_written() {
    if (selected_frame_.empty()) return WireError::InvalidState;
    const auto error = transfers_->complete_chunk();
    if (error == WireError::None) selected_frame_.clear();
    return error;
}

WireError SessionCodec::emit(Opcode opcode, std::string_view payload, std::string& frame,
                             const std::function<WireError()>& commit, bool queued) {
    if ((eof_ && opcode != Opcode::Error) || (!queued && !selected_frame_.empty())) return WireError::InvalidState;
    if (reader_.error() != WireError::None && opcode != Opcode::Error) return reader_.error();
    if (const auto error = allow(opcode, local_); error != WireError::None) return error;
    const bool negotiated = phase_ == SessionPhase::Negotiated || phase_ == SessionPhase::Launching ||
                            phase_ == SessionPhase::Stopping;
    const auto& profile = negotiated ? selection_->effective : capabilities_.ceiling;
    const auto enabled = negotiated ? selection_->enabled : core_capabilities;
    std::string made;
    if (const auto error = encode_frame(opcode, payload, local_, profile, enabled, made);
        error != WireError::None) return error;
    if (commit) {
        if (const auto error = commit(); error != WireError::None) return error;
    }
    if (const auto error = apply(opcode, payload); error != WireError::None) return error;
    if (eof_) phase_ = SessionPhase::Ended;
    frame = std::move(made);
    return WireError::None;
}

WireError SessionCodec::receive(std::string_view bytes, const FrameSink& application) {
    if (eof_) return *eof_ == WireError::None ? WireError::InvalidState : *eof_;
    FrameSink sink;
    sink.header = [&](const Header& header) {
        if (const auto error = allow(header.opcode, peer(local_)); error != WireError::None) return error;
        if (!transfers_ && (header.opcode == Opcode::Offer || drain_control(header.opcode))) {
            return WireError::MediaNotAdmitted;
        }
        return application.header ? application.header(header) : WireError::None;
    };
    sink.frame = [&](const Header& header, std::string_view body) {
        if (const auto error = apply(header.opcode, body); error != WireError::None) return error;
        if (header.opcode == Opcode::Offer) {
            if (const auto error = transfers_->offer(body); error != WireError::None) return error;
        } else if (drain_control(header.opcode)) {
            if (const auto error = transfers_->control(header.opcode, body); error != WireError::None) return error;
        }
        return application.frame ? application.frame(header, body) : WireError::None;
    };
    sink.begin_chunk = [&](const ChunkPrefix& chunk) {
        const auto error = transfers_->begin_chunk(chunk);
        if (error != WireError::None || transfers_->discarding(chunk.transfer)) return error;
        if (!application.begin_chunk || !application.chunk_data) return WireError::MediaNotAdmitted;
        return application.begin_chunk(chunk);
    };
    sink.chunk_data = [&](std::string_view data, bool last) {
        const auto chunk = *transfers_->selected_;
        if (!transfers_->discarding(chunk.transfer)) {
            if (!application.chunk_data) return WireError::MediaNotAdmitted;
            if (const auto error = application.chunk_data(data, last); error != WireError::None) return error;
        }
        if (!last) return WireError::None;
        if (const auto error = transfers_->complete_chunk(); error != WireError::None) return error;
        return transfers_->free_staging(chunk.transfer, chunk.offset + chunk.bytes);
    };
    return reader_.feed(bytes, sink);
}

WireError SessionCodec::finish() {
    if (eof_) return *eof_;
    const auto error = reader_.finish();
    eof_ = error != WireError::None ? error
        : phase_ == SessionPhase::Ended ? WireError::None : WireError::UnexpectedEof;
    return *eof_;
}

bool SessionCodec::first_content_accepted() {
    if (local_ != Role::Client || phase_ != SessionPhase::Launching || stage_ < 5) return false;
    local_content_accepted_ = true;
    return true;
}

}  // namespace xgshell::protocol
