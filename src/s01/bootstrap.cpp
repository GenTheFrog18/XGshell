#include "xgshell/s01/ssh_transport.hpp"

#include "protocol/bytes.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace xgshell::s01 {
namespace {

using namespace protocol;
using Clock = std::chrono::steady_clock;

SshResult wait_for(int fd, short event, Deadline deadline) {
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (left <= 0) return {SshStatus::Timeout, "bootstrap deadline expired"};
        pollfd poller{fd, event, 0};
        const int result = ::poll(&poller, 1, static_cast<int>(std::min<long long>(INT_MAX, left)));
        if (result < 0 && errno == EINTR) continue;
        if (result < 0 || (poller.revents & POLLNVAL)) return {SshStatus::Io, "poll bootstrap stdio"};
        if (result > 0) return {};
    }
}

SshResult write_stdio(int fd, std::string_view bytes, Deadline deadline) {
    while (!bytes.empty()) {
        const auto ready = wait_for(fd, POLLOUT, deadline);
        if (ready.status != SshStatus::Ok) return ready;
        const auto count = ::write(fd, bytes.data(), bytes.size());
        if (count > 0) bytes.remove_prefix(static_cast<std::size_t>(count));
        else if (count == 0 || (errno != EINTR && errno != EAGAIN)) return {SshStatus::Io, "write bootstrap stdout"};
    }
    return {};
}

SshResult read_stdio(int fd, std::string& bytes, Deadline deadline) {
    char buffer[16384];
    for (;;) {
        const auto ready = wait_for(fd, POLLIN, deadline);
        if (ready.status != SshStatus::Ok) return ready;
        const auto count = ::read(fd, buffer, sizeof(buffer));
        if (count > 0) {
            bytes.assign(buffer, static_cast<std::size_t>(count));
            return {};
        }
        if (count == 0) return {SshStatus::Eof, "bootstrap input closed"};
        if (errno != EINTR && errno != EAGAIN) return {SshStatus::Io, "read bootstrap stdin"};
    }
}

bool usable(const BootstrapResult& result) {
    return result.stream.status == SshStatus::Ok && result.wire == WireError::None && !result.peer;
}

FrameSink bootstrap_sink(SessionCodec& codec, BootstrapResult& result,
                         const std::function<SshResult(std::string_view)>& write,
                         LaunchRequest* launch) {
    FrameSink sink;
    sink.frame = [&codec, &result, write, launch](const Header& header, std::string_view payload) {
        if (header.opcode == Opcode::Error) {
            Reader reader(payload);
            result.peer = PeerError{reader.u64(), reader.u16(), reader.u16()};
        } else if (header.opcode == Opcode::Launch && launch) {
            return parse_launch(payload, codec.selection()->effective, *launch);
        } else if (header.opcode == Opcode::Ping) {
            std::string reply;
            if (const auto error = codec.send(Opcode::Pong, payload, reply); error != WireError::None) return error;
            result.stream = write(reply);
        }
        return WireError::None;
    };
    return sink;
}

BootstrapResult failure_wire(WireError error) {
    return {{}, error, {}};
}

void send_failure(SessionCodec& codec, std::uint64_t request, std::uint16_t stage, std::uint16_t code,
                  std::string_view detail, Deadline deadline) {
    std::string payload, frame;
    append(payload, request);
    append(payload, stage);
    append(payload, code);
    append(payload, static_cast<std::uint16_t>(detail.size()));
    payload.append(detail);
    if (codec.send(Opcode::Error, payload, frame) == WireError::None) {
        write_stdio(STDOUT_FILENO, frame, deadline);
    }
}

bool set_nonblocking(int fd) {
    const auto flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

std::uint16_t failure_code(const BootstrapResult& result) {
    if (result.stream.status == SshStatus::Timeout) return 9;
    if (result.wire == WireError::Truncated) return 1;
    if (result.stream.status != SshStatus::Ok) return 8;
    switch (result.wire) {
    case WireError::VersionMismatch: return 2;
    case WireError::IncompatibleCapabilities:
    case WireError::InvalidProfile: return 3;
    case WireError::InvalidState: return 4;
    default: return 1;
    }
}

}  // namespace

BootstrapResult send_remote_launch(SshChannel& channel, protocol::SessionCodec& codec,
                                   const protocol::LaunchRequest& launch, Deadline deadline) {
    if (codec.phase() != SessionPhase::Intro) return failure_wire(WireError::InvalidState);
    BootstrapResult result;
    const auto write = [&](std::string_view bytes) { return channel.write(bytes, deadline); };
    const auto sink = bootstrap_sink(codec, result, write, nullptr);
    std::string input, frame;
    while (codec.phase() != SessionPhase::Negotiated) {
        result.stream = channel.read(input, deadline);
        if (result.stream.status == SshStatus::Eof) result.wire = codec.finish();
        if (!usable(result)) return result;
        result.wire = codec.receive(input, sink);
        if (!usable(result)) return result;
        if (codec.phase() == SessionPhase::Selection) {
            result.wire = codec.send_selection(frame);
            if (!usable(result)) return result;
            result.stream = write(frame);
            if (!usable(result)) return result;
        }
    }
    const auto encoded = codec.send(Opcode::Launch, payload_for(launch), frame);
    if (encoded != WireError::None) return failure_wire(encoded);
    result.stream = write(frame);
    return result;
}

BootstrapResult read_remote_launch(int input, int output, protocol::SessionCodec& codec,
                                   protocol::LaunchRequest& launch, Deadline deadline) {
    BootstrapResult result;
    LaunchRequest request;
    const auto write = [&](std::string_view bytes) { return write_stdio(output, bytes, deadline); };
    const auto sink = bootstrap_sink(codec, result, write, &request);
    std::string bytes, frame;
    result.wire = codec.send_hello(frame);
    if (!usable(result)) return result;
    result.stream = write(frame);
    while (usable(result)) {
        result.stream = read_stdio(input, bytes, deadline);
        if (result.stream.status == SshStatus::Eof) result.wire = codec.finish();
        if (!usable(result)) break;
        result.wire = codec.receive(bytes, sink);
        if (!usable(result)) break;
        if (codec.phase() == SessionPhase::Confirmation) {
            result.wire = codec.send_ack(frame);
            if (!usable(result)) break;
            result.stream = write(frame);
        } else if (codec.phase() == SessionPhase::Launching && request.request != 0) {
            launch = std::move(request);
            return result;
        } else if (codec.phase() == SessionPhase::Stopping) {
            return failure_wire(WireError::InvalidState);
        }
    }
    return result;
}

int run_stdio_bootstrap() {
    struct sigaction ignore_pipe {};
    ignore_pipe.sa_handler = SIG_IGN;
    ::sigemptyset(&ignore_pipe.sa_mask);
    if (::sigaction(SIGPIPE, &ignore_pipe, nullptr) < 0 ||
        !set_nonblocking(STDIN_FILENO) || !set_nonblocking(STDOUT_FILENO)) return 1;

    const auto deadline = Clock::now() + std::chrono::seconds(60);
    SessionCodec codec(Role::Server, {});
    LaunchRequest launch;
    const auto result = read_remote_launch(STDIN_FILENO, STDOUT_FILENO, codec, launch, deadline);
    if (usable(result)) {
        // M2-05 hands this validated request to the isolated session controller.
        // Running the application here would bypass display ownership and liveness.
        send_failure(codec, launch.request, 3, 12, "session controller not available", deadline);
    } else if (!result.peer) {
        send_failure(codec, 0, 1, failure_code(result), "bootstrap failed", deadline);
    }
    return 1;
}

}  // namespace xgshell::s01
