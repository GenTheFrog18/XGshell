#pragma once

#include "xgshell/protocol/session_codec.hpp"

#include <chrono>
#include <memory>

namespace xgshell::transport {

using Deadline = std::chrono::steady_clock::time_point;

enum class SshStatus {
    Ok, WouldBlock, Destination, Configuration, Trust, Route, Spawn, Io, Timeout, Eof, Cleanup, Canceled,
};

struct SshResult {
    SshStatus status = SshStatus::Ok;
    // Static, sanitized text. SSH output is kept separately.
    const char* detail = "";
};

// Config path stays local-only and the deadline covers ssh -G inspection too.
class SshChannel {
public:
    enum class Command { Session, Check };
    static std::unique_ptr<SshChannel> open(std::string_view destination, Deadline deadline,
                                           SshResult& result, const std::string& config = {},
                                           const std::function<bool()>& canceled = {},
                                           Command command = Command::Session);
    ~SshChannel();

    SshResult read(std::string& bytes, Deadline deadline);
    SshResult read_ready(std::string& bytes);
    SshResult read_into(char* buffer, std::size_t capacity, std::size_t& received);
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

// Ok means launch reached the stream and the caller keeps the negotiated codec.
BootstrapResult send_remote_launch(SshChannel& channel, protocol::SessionCodec& codec,
                                   const protocol::LaunchRequest& launch, Deadline deadline);

// Caller owns nonblocking stdio descriptors and ignores SIGPIPE.
BootstrapResult read_remote_launch(int input, int output, protocol::SessionCodec& codec,
                                   protocol::LaunchRequest& launch, Deadline deadline);

}  // namespace xgshell::transport
