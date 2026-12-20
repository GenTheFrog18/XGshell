#pragma once

#include "xgshell/protocol/session_codec.hpp"

#include <chrono>
#include <memory>

namespace xgshell::s01 {

using Deadline = std::chrono::steady_clock::time_point;

enum class SshStatus {
    Ok, WouldBlock, Destination, Configuration, Trust, Route, Spawn, Io, Timeout, Eof, Cleanup, Canceled,
};

struct SshResult {
    SshStatus status = SshStatus::Ok;
    // Static, sanitized text. SSH output is kept separately.
    const char* detail = "";
};

// The optional config path is a trusted local setting. It is never supplied by
// the remote endpoint. The deadline includes effective-config evaluation.
class SshChannel {
public:
    static std::unique_ptr<SshChannel> open(std::string_view destination, Deadline deadline,
                                           SshResult& result, const std::string& config = {},
                                           const std::function<bool()>& canceled = {});
    ~SshChannel();

    SshResult read(std::string& bytes, Deadline deadline);
    SshResult read_ready(std::string& bytes);
    SshResult write_ready(std::string_view bytes, std::size_t& written);
    SshResult write_batch_ready(const std::string_view* parts, std::size_t count, std::size_t& written);
    // A failed write leaves the stream unusable for further frames.
    SshResult write(std::string_view bytes, Deadline deadline);
    SshResult close_write();
    SshResult stop();
    [[nodiscard]] int protocol_fd() const noexcept;
    [[nodiscard]] int diagnostics_fd() const noexcept;
    std::string take_diagnostics();

private:
    struct State;
    explicit SshChannel(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

struct PeerError {
    std::uint64_t request;
    std::uint16_t stage;
    std::uint16_t code;
};

bool valid_ssh_destination(std::string_view destination);

struct BootstrapResult {
    SshResult stream;
    protocol::WireError wire = protocol::WireError::None;
    std::optional<PeerError> peer;
};

// Ok means the validated LAUNCH went onto the stream, before any application
// startup or first-content result. The worker retains the negotiated codec.
BootstrapResult send_remote_launch(SshChannel& channel, protocol::SessionCodec& codec,
                                   const protocol::LaunchRequest& launch, Deadline deadline);

// Handoff for the remote session controller. The caller owns nonblocking stdin
// and stdout descriptors and handles SIGPIPE for its process.
BootstrapResult read_remote_launch(int input, int output, protocol::SessionCodec& codec,
                                   protocol::LaunchRequest& launch, Deadline deadline);

}  // namespace xgshell::s01
