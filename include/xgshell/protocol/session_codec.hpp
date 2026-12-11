#pragma once

#include "xgshell/protocol/wire.hpp"

#include <optional>

namespace xgshell::protocol {

enum class SessionPhase { Intro, Selection, Confirmation, Negotiated, Launching, Stopping, Ended };

// Shared by both protocol endpoints. The transport sends handshake frames
// explicitly so a peer cannot advance by guessing an unsent acknowledgment.
class SessionCodec {
public:
    SessionCodec(Role local, Hello capabilities, std::optional<Profile> preferred = std::nullopt);

    WireError send_hello(std::string& frame);
    WireError send_selection(std::string& frame);
    WireError send_ack(std::string& frame);
    WireError send(Opcode opcode, std::string_view payload, std::string& frame);
    WireError receive(std::string_view bytes, const FrameSink& application = {});
    WireError finish();

    SessionPhase phase() const { return phase_; }
    const std::optional<Selection>& selection() const { return selection_; }

    // Called by the local GUI owner after accepting qualifying first content.
    bool first_content_accepted();

private:
    WireError emit(Opcode opcode, std::string_view payload, std::string& frame);
    WireError allow(Opcode opcode, Role sender) const;
    WireError apply(Opcode opcode, std::string_view payload);

    Role local_;
    Hello capabilities_;
    std::optional<Profile> preferred_;
    FrameReader reader_;
    SessionPhase phase_ = SessionPhase::Intro;
    std::optional<Hello> server_;
    std::optional<Selection> selection_;
    unsigned stage_ = 2;
    std::uint64_t launch_request_ = 0;
    std::uint64_t stop_request_ = 0;
    unsigned launch_flags_ = 0;
    bool local_content_accepted_ = false;
    std::optional<WireError> eof_;
};

}  // namespace xgshell::protocol
