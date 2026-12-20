#include "xgshell/s01/ssh_transport.hpp"

#include "protocol/bytes.hpp"
#include "s01/child_process.hpp"

#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using namespace xgshell::protocol;
using namespace xgshell::s01;
using Clock = std::chrono::steady_clock;

void require(bool ok, const char* context) {
    if (!ok) throw std::runtime_error(context);
}

struct Scratch {
    fs::path path;
    Scratch() {
        auto pattern = (fs::temp_directory_path() / "xgshell-ssh-test.XXXXXX").string();
        require(::mkdtemp(pattern.data()) != nullptr, "create fixture directory");
        path = pattern;
    }
    ~Scratch() { std::error_code error; fs::remove_all(path, error); }
};

LaunchRequest fixture_launch() {
    LaunchRequest result;
    result.request = 27;
    result.absolute_path = true;
    result.executable = "/fixture/arg sink";
    result.width = 1280;
    result.height = 720;
    result.arguments = {"", "text with space", "quotes '\"", "$(echo literal)", "a;b", "\\", "雪"};
    return result;
}

FrameSink error_sink(std::optional<PeerError>& failed) {
    FrameSink sink;
    sink.frame = [&](const Header& header, std::string_view payload) {
        require(header.opcode == Opcode::Error, "expected a typed ERROR frame");
        Reader reader(payload);
        failed = PeerError{reader.u64(), reader.u16(), reader.u16()};
        return WireError::None;
    };
    return sink;
}

void verify_policy() {
    Scratch scratch;
    const auto config = (scratch.path / "ssh_config").string();
    const auto known_hosts = (scratch.path / "known_hosts").string();
    std::ofstream(known_hosts) << "# Temporary fixture\n";
    SshResult result;
    for (const auto* value : {"-oProxyCommand=x", "ssh://name", "user:password@host", "x -t",
                               "user@@host", "[bad-ipv6]", "bad/host", "a\nb", "@host"}) {
        require(!SshChannel::open(value, Clock::now() + 2s, result, config) &&
                result.status == SshStatus::Destination, "unsafe destination not rejected");
    }
    require(!SshChannel::open(std::string_view("test\0host", 9), Clock::now() + 2s, result, config) &&
            result.status == SshStatus::Destination, "embedded NUL in destination");
    const auto test_config = [&](std::string_view extra, SshStatus expected, std::chrono::milliseconds wait = 3s) {
        std::ofstream(config) << "Host *\nHostName 127.0.0.1\nPort 65535\n"
                              << "GlobalKnownHostsFile none\n" << extra;
        require(!SshChannel::open("fixture", Clock::now() + wait, result, config) &&
                result.status == expected, "unexpected effective SSH policy result");
    };
    const auto trust = "UserKnownHostsFile " + known_hosts + "\n";
    test_config("UserKnownHostsFile /dev/null\n", SshStatus::Trust);
    test_config(trust + "VerifyHostKeyDNS yes\n", SshStatus::Trust);
    test_config(trust + "KnownHostsCommand /bin/true\n", SshStatus::Trust);
    test_config(trust + "ProxyJump example.invalid\n", SshStatus::Route);
    test_config(trust + "ProxyCommand /bin/false\n", SshStatus::Route);
    test_config(trust + "RemoteCommand echo conflicting\n", SshStatus::Configuration);
    test_config(trust + "LocalCommand echo local\n", SshStatus::Configuration);
    test_config(trust + "ProxyUseFdpass yes\n", SshStatus::Configuration);
    test_config(trust + "Match exec \"/bin/sleep 1\"\n", SshStatus::Timeout, 100ms);
}

struct StdioChild {
    int pipe = -1;
    OwnedProcess child;
    explicit StdioChild(const std::vector<std::string>& command) {
        int pair[2];
        require(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0, "stdio socket pair");
        const ChildStreams streams{pair[1], pair[1], STDERR_FILENO};
        child.kind = ProcessKind::Ssh;
        child.label = "bootstrap test";
        const bool started = spawn_child(child, command, {}, -1, -1, nullptr, &streams);
        ::close(pair[1]);
        if (!started) ::close(pair[0]);
        require(started, "launch private stdio fixture");
        pipe = pair[0];
    }
    ~StdioChild() {
        ::close(pipe);
        stop_child(child, 100, 1000);
    }
    std::string read() {
        pollfd fd{pipe, POLLIN, 0};
        require(::poll(&fd, 1, 3000) > 0, "stdio fixture read deadline");
        char bytes[4096];
        const auto count = ::recv(pipe, bytes, sizeof(bytes), 0);
        require(count >= 0, "stdio fixture read error");
        return {bytes, static_cast<std::size_t>(count)};
    }
    void write(std::string_view bytes) {
        while (!bytes.empty()) {
            const auto count = ::send(pipe, bytes.data(), bytes.size(), MSG_NOSIGNAL);
            require(count > 0, "stdio fixture write error");
            bytes.remove_prefix(static_cast<std::size_t>(count));
        }
    }
    int exit_status() {
        std::optional<int> status;
        for (const auto deadline = Clock::now() + 3s; !status && Clock::now() < deadline;) {
            require(child_exit(child, status, nullptr), "observe stdio fixture exit");
            if (!status) std::this_thread::sleep_for(2ms);
        }
        require(status.has_value(), "stdio fixture exit deadline");
        return *status;
    }
};

int verify_received_launch() {
    require(!::isatty(STDIN_FILENO) && !::isatty(STDOUT_FILENO), "bootstrap is running on a PTY");
    for (const int fd : {STDIN_FILENO, STDOUT_FILENO}) {
        const auto flags = ::fcntl(fd, F_GETFL);
        require(flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0, "use nonblocking bootstrap stdio");
    }
    SessionCodec codec(Role::Server, {});
    LaunchRequest parsed;
    const auto result = read_remote_launch(STDIN_FILENO, STDOUT_FILENO, codec, parsed, Clock::now() + 3s);
    require(result.stream.status == SshStatus::Ok && result.wire == WireError::None && !result.peer,
            "remote rejected literal launch");
    require(payload_for(parsed) == payload_for(fixture_launch()), "argv changed at remote boundary");
    std::cerr << "literal argv verified \x1b[31m" << std::string(6000, 'x') << '\n';
    return 0;
}

void verify_stdio(const char* server) {
    StdioChild child({server, "--stdio-v1"});
    SessionCodec client(Role::Client, {});
    const auto until = [&](SessionPhase phase, const FrameSink& sink = {}) {
        while (client.phase() == phase) {
            const auto bytes = child.read();
            require(!bytes.empty() && client.receive(bytes, sink) == WireError::None, "invalid bootstrap bytes");
        }
    };
    until(SessionPhase::Intro);
    std::string wire;
    require(client.send_selection(wire) == WireError::None, "build SELECT");
    for (const auto byte : wire) child.write({&byte, 1});
    until(SessionPhase::Confirmation);
    // Exercise the real binary bootstrap in the default test without creating a
    // display. The optional private-display test covers LAUNCH and cleanup.
    require(::shutdown(child.pipe, SHUT_WR) == 0, "close before LAUNCH");
    std::optional<PeerError> failure;
    until(SessionPhase::Negotiated, error_sink(failure));
    require(failure && failure->request == 0 && failure->stage == 1 && failure->code == 8,
            "missing typed peer loss before LAUNCH");
    require(child.exit_status() == 1, "production bootstrapping boundary exit status");
}

void verify_stdio_half_close(const char* server) {
    StdioChild child({server, "--stdio-v1"});
    SessionCodec client(Role::Client, {});
    while (client.phase() == SessionPhase::Intro) {
        const auto bytes = child.read();
        require(!bytes.empty() && client.receive(bytes) == WireError::None, "read binary HELLO before half-close");
    }
    std::string partial;
    require(client.send_selection(partial) == WireError::None, "build SELECT before half-close");
    child.write(std::string_view(partial).substr(0, header_size + 3));
    require(::shutdown(child.pipe, SHUT_WR) == 0, "half-close partial SELECT");
    std::optional<PeerError> failure;
    const auto sink = error_sink(failure);
    while (!failure) {
        const auto bytes = child.read();
        require(!bytes.empty() && client.receive(bytes, sink) == WireError::None, "remote reported broken bootstrap");
    }
    require(failure->request == 0 && failure->stage == 1 && failure->code == 1, "half-close was not fatal");
    require(child.exit_status() == 1, "early half-close exit status");
}

void verify_network(const char* config, const char* alias, std::string_view expected) {
    const auto deadline = Clock::now() + 8s;
    SshResult io;
    auto peer = SshChannel::open(alias, deadline, io, config);
    require(peer && io.status == SshStatus::Ok, io.detail);
    SessionCodec codec(Role::Client, {});
    const auto result = send_remote_launch(*peer, codec, fixture_launch(), deadline);
    if (expected == "closed" || expected == "changed" || expected == "unknown" || expected == "auth-failure") {
        require(result.stream.status == SshStatus::Eof && codec.phase() == SessionPhase::Intro,
                "SSH peer should close before bootstrap");
        const auto diagnostics = peer->take_diagnostics();
        if (expected == "changed") {
            require(diagnostics.find("REMOTE HOST IDENTIFICATION HAS CHANGED") != diagnostics.npos,
                    "missing changed-key rejection from OpenSSH");
        } else if (expected == "unknown") {
            require(diagnostics.find("host key is known") != diagnostics.npos,
                    "missing unknown-key rejection from OpenSSH");
        } else if (expected == "auth-failure") {
            require(diagnostics.find("Permission denied") != diagnostics.npos,
                    "missing authentication rejection from OpenSSH");
        }
    } else if (expected == "banner") {
        require(result.wire == WireError::BadMagic, "unexpected remote stdout must fail framing");
    } else {
        require(result.stream.status == SshStatus::Ok && result.wire == WireError::None && !result.peer,
                "negotiated LAUNCH did not reach the SSH stream");
        std::string bytes;
        if (expected == "literal") {
            require(peer->read(bytes, deadline).status == SshStatus::Eof, "literal fixture returns no success frame");
            const auto diagnostics = peer->take_diagnostics();
            require(diagnostics.find("literal argv verified") != diagnostics.npos &&
                    diagnostics.size() <= 4096 && diagnostics.find('\x1b') == diagnostics.npos,
                    "SSH diagnostics separated, bounded and sanitized");
        } else {
            std::optional<PeerError> failure;
            const auto fatal = error_sink(failure);
            FrameSink sink;
            sink.frame = [&](const Header& header, std::string_view body) {
                return header.opcode == Opcode::Stage ? WireError::None : fatal.frame(header, body);
            };
            while (!failure) {
                require(peer->read(bytes, deadline).status == SshStatus::Ok &&
                        codec.receive(bytes, sink) == WireError::None, "read typed failure through SSH");
            }
            require(failure->request == 27 && failure->stage == 4 && failure->code == 7,
                    "wrong typed exec failure");
        }
    }
    require(peer->stop().status == SshStatus::Ok, "stop scoped OpenSSH child");
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--verify-launch") return verify_received_launch();
        if (argc == 5 && std::string_view(argv[1]) == "--network") {
            verify_network(argv[2], argv[3], argv[4]);
        } else {
            require(argc == 2, "server fixture executable required");
            verify_policy();
            verify_stdio(argv[1]);
            verify_stdio_half_close(argv[1]);
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
