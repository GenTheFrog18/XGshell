#include "xgshell/server/session_supervisor.hpp"
#include "xgshell/transport/session_controller.hpp"

#include "protocol/bytes.hpp"
#include "common/child_process.hpp"

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;
using namespace xgshell::protocol;
using namespace xgshell::common;
using namespace xgshell::transport;
using xgshell::server::run_controlled_stdio_session;
using xgshell::server::run_readiness_probe;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

void check(bool good, const char* context) {
    if (!good) throw std::runtime_error(context);
}

LaunchRequest request(std::string program = "/bin/true") {
    LaunchRequest value;
    value.request = 1;
    value.absolute_path = true;
    value.width = 640;
    value.height = 480;
    value.executable = std::move(program);
    return value;
}

SessionTiming quick_timing() {
    SessionTiming timing;
    timing.bootstrap = 2s;
    timing.ssh_start = 500ms;
    timing.display_start = 500ms;
    timing.first_content = 5s;
    timing.ping_interval = 50ms;
    timing.pong_deadline = 150ms;
    timing.shutdown = 2s;
    return timing;
}

void deliver(SessionController& source, SessionController& dest, Deadline now) {
    const std::string message(source.outgoing());
    check(!message.empty(), "missing expected frame");
    source.written(message.size(), now);
    dest.receive(message, now);
}

void handshake(SessionController& server, SessionController& client, Deadline now) {
    deliver(server, client, now); // HELLO
    deliver(client, server, now); // SELECT
    deliver(server, client, now); // ACK
    deliver(client, server, now); // LAUNCH
    check(server.launch() && !client.started(), "LAUNCH handoff or startup fence failed");
}

void local_timers() {
    const Deadline zero{};
    auto timers = quick_timing();
    timers.first_content = 90ms;
    SessionController server(Role::Server, zero, timers);
    SessionController client(Role::Client, zero, timers, request());
    handshake(server, client, zero);
    for (unsigned stage : {3, 4, 5}) {
        check(server.report_stage(stage, zero), "publish server stage");
        deliver(server, client, zero);
    }
    check(!client.started(), "remote stages cannot establish first content");
    client.tick(zero + 90ms);
    check(client.failure() == SessionFailure::FirstContentTimeout && client.ended(),
          "first-content deadline did not fire");

    auto wait = timers;
    wait.wait_forever = true;
    SessionController forever(Role::Client, zero, wait, request());
    forever.tick(zero + wait.ssh_start);
    check(!forever.ended(), "wait-forever did not suppress local stage timeout");
    forever.tick(zero + wait.bootstrap);
    check(forever.failure() == SessionFailure::Bootstrap, "wait-forever suppressed bootstrap peer deadline");

    SessionController pending(Role::Client, zero, wait, request());
    check(pending.request_stop(1, zero) && pending.ended(), "cancel while awaiting bootstrap");

    SessionController display(Role::Client, zero, timers, request());
    SessionController display_peer(Role::Server, zero, timers);
    handshake(display_peer, display, zero);
    display.tick(zero + timers.display_start);
    check(display.failure() == SessionFailure::DisplayTimeout, "display startup deadline did not fire");
}

void terminal_controls_keep_queue_capacity() {
    const Deadline zero{};
    SessionController server(Role::Server, zero, quick_timing());
    SessionController client(Role::Client, zero, quick_timing(), request());
    server.enable_media(ReservationPool(8 * 1024 * 1024));
    client.enable_media(ReservationPool(8 * 1024 * 1024));
    handshake(server, client, zero);
    for (unsigned stage : {3, 4, 5}) {
        check(server.report_stage(stage, zero), "stage before control backlog");
        deliver(server, client, zero);
    }
    check(client.first_content_accepted(zero), "fixture startup accepted");
    std::string body;
    append(body, std::uint64_t{1});
    append(body, std::uint64_t{1});
    append(body, std::uint8_t{1});
    append(body, std::uint32_t{0});
    append(body, std::uint32_t{0});
    unsigned count = 0;
    while (count < 260 && client.request(Opcode::WindowRequest, body)) ++count;
    check(count == 224, "ordinary frames stop before consuming the reserve");
    client.tick(zero + 50ms); // Queue a scheduled heartbeat into the reserve.
    check(client.failure() == SessionFailure::None && client.request_stop(1, zero + 50ms),
          "heartbeat and STOP fit despite ordinary backlog");
    const auto time = zero + 50ms;
    for (unsigned i = 0; i < count; ++i) {
        Reader header(client.outgoing());
        header.u32();
        header.u16();
        check(header.u16() == static_cast<unsigned>(Opcode::WindowRequest), "FIFO keeps ordinary requests intact");
        client.written(client.outgoing().size(), time);
    }
    for (const auto expected : {Opcode::Ping, Opcode::Stop}) {
        Reader header(client.outgoing());
        header.u32();
        header.u16();
        check(header.u16() == static_cast<unsigned>(expected), "essential order preserved");
        client.written(client.outgoing().size(), time);
    }
    check(client.outgoing().empty(), "all essential frames written");
}

void watchdogs() {
    const Deadline zero{};
    auto timing = quick_timing();
    timing.wait_forever = true;
    SessionController server(Role::Server, zero, timing);
    SessionController client(Role::Client, zero, timing, request());
    handshake(server, client, zero);
    const auto scheduled = zero + timing.ping_interval;
    client.tick(scheduled);
    const std::string ping(client.outgoing());
    check(ping.size() == header_size + 16, "expected one correlated challenge");
    std::string early;
    check(encode_frame(Opcode::Pong, std::string_view(ping).substr(header_size), Role::Server,
                       reference_profile, core_capabilities, early) == WireError::None,
          "make reply to a challenge that has not reached the stream");
    client.receive(early, scheduled);
    // A partial write does not move the absolute deadline.
    client.written(3, scheduled);
    check(client.outgoing().size() == ping.size() - 3, "preserve selected frame suffix");
    client.tick(scheduled + timing.pong_deadline);
    check(client.failure() == SessionFailure::PeerTimeout, "write backpressure paused the watchdog");

    SessionController before_launch_server(Role::Server, zero, timing);
    SessionController before_launch_client(Role::Client, zero, timing, request());
    deliver(before_launch_server, before_launch_client, zero);
    deliver(before_launch_client, before_launch_server, zero);
    deliver(before_launch_server, before_launch_client, zero);
    before_launch_server.tick(scheduled);
    check(!before_launch_server.outgoing().empty(), "server watchdog not armed before LAUNCH");
    before_launch_server.tick(scheduled + timing.pong_deadline);
    check(before_launch_server.failure() == SessionFailure::PeerTimeout, "pre-launch peer stall not bounded");

    // Keep the independent server PING from preceding the PONG under test.
    auto server_timing = timing;
    server_timing.ping_interval = 1s;
    SessionController good_server(Role::Server, zero, server_timing);
    SessionController good_client(Role::Client, zero, timing, request());
    handshake(good_server, good_client, zero);
    for (unsigned stage : {3, 4, 5}) {
        check(good_server.report_stage(stage, zero), "publish ordered stage");
        deliver(good_server, good_client, zero);
    }
    check(good_client.first_content_accepted(zero), "explicit local acceptance was not honored");
    good_client.tick(scheduled);
    const std::string first_ping(good_client.outgoing());
    deliver(good_client, good_server, scheduled);
    const std::string old_pong(good_server.outgoing());
    const auto before = good_client.traffic();
    deliver(good_server, good_client, scheduled + 7ms);
    check(good_client.traffic().replies == 1 && good_client.traffic().last_round_trip == 7ms &&
          good_client.traffic().received == before.received + old_pong.size() &&
          good_client.traffic().sent == good_server.traffic().received, "correlated heartbeat and protocol bytes");
    const auto next = scheduled + 7ms + timing.ping_interval;
    good_client.tick(next);
    deliver(good_client, good_server, next);
    std::string wrong = old_pong;
    wrong.replace(header_size, 8, good_server.outgoing().substr(header_size, 8));
    good_client.receive(wrong, next + 1ms); // Current sequence, stale nonce.
    good_client.receive(old_pong, next + 2ms);
    std::string other_ping;
    check(encode_frame(Opcode::Ping, std::string_view(first_ping).substr(header_size), Role::Server,
                       reference_profile, core_capabilities, other_ping) == WireError::None,
          "make unrelated valid peer challenge");
    good_client.receive(other_ping, next + 3ms);
    good_client.tick(next + timing.pong_deadline);
    check(good_client.traffic().replies == 1 && good_client.traffic().challenges == 2 &&
          good_client.traffic().timeouts == 1, "stale replies did not become timing samples");
    check(good_client.failure() == SessionFailure::PeerTimeout,
          "unrelated traffic or stale replies reset the peer deadline");
}

void terminal_results() {
    const Deadline zero{};
    SessionTiming timing;
    SessionController server(Role::Server, zero, timing);
    SessionController client(Role::Client, zero, timing, request());
    handshake(server, client, zero);
    server.report_exit({RemoteExitKind::Normal, 0, true}, zero);
    deliver(server, client, zero);
    check(client.exit() && client.exit()->cleanup_complete && !client.started() &&
          client.failure() == SessionFailure::Remote, "exit zero before first content looked successful");

    SessionController stopping_server(Role::Server, zero, timing);
    SessionController stopping_client(Role::Client, zero, timing, request());
    handshake(stopping_server, stopping_client, zero);
    check(stopping_client.request_stop(1, zero), "send scoped STOP");
    deliver(stopping_client, stopping_server, zero);
    check(stopping_server.stopping(), "STOP did not reach cleanup owner");
    stopping_server.report_exit({RemoteExitKind::Stopped, 0, true}, zero);
    deliver(stopping_server, stopping_client, zero);
    check(stopping_client.exit() && stopping_client.exit()->cleanup_complete &&
          stopping_client.failure() == SessionFailure::None, "STOP correlation or cleanup outcome failed");
}

void grace_after_accepted_content() {
    const Deadline zero{};
    SessionTiming timing;
    SessionController server(Role::Server, zero, timing);
    SessionController client(Role::Client, zero, timing, request());
    handshake(server, client, zero);
    for (unsigned stage : {3, 4, 5}) {
        check(server.report_stage(stage, zero), "publish stage before grace");
        deliver(server, client, zero);
    }
    std::uint64_t event = 0;
    const auto count = [&](std::uint32_t windows, Deadline at) {
        std::string payload, frame;
        append(payload, ++event);
        append(payload, windows);
        check(encode_frame(Opcode::ManagedCount, payload, Role::Server, reference_profile,
                           core_capabilities, frame) == WireError::None, "build managed count event");
        client.receive(frame, at);
    };
    count(1, zero);
    count(0, zero);
    client.tick(zero + timing.grace);
    check(!client.stopping(), "empty startup incorrectly starts last-window grace");
    count(1, zero + timing.grace);
    check(client.first_content_accepted(zero + timing.grace), "record explicit content for grace");
    count(0, zero + timing.grace);
    count(1, zero + timing.grace + 1ms);
    client.tick(zero + timing.grace * 2);
    check(!client.stopping(), "managed window returning did not cancel grace");
    count(0, zero + timing.grace * 2);
    client.tick(zero + timing.grace * 3);
    check(client.stopping() && !client.outgoing().empty(), "last-window grace did not request bounded STOP");
}

struct Scratch {
    fs::path dir;
    Scratch() {
        auto name = (fs::temp_directory_path() / "xgshell-controller-test.XXXXXX").string();
        check(::mkdtemp(name.data()) != nullptr, "make fixture-private directory");
        dir = name;
    }
    ~Scratch() { std::error_code error; fs::remove_all(dir, error); }
};

struct TestChild {
    OwnedProcess process;
    int io = -1;
    int fill = -1;
    TestChild(const std::vector<std::string>& command,
              std::vector<std::pair<std::string, std::string>> env, bool blocked = false) {
        int pairs[2];
        check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pairs) == 0, "make stdio transport");
        process.label = "private test server";
        process.kind = ProcessKind::Ssh;
        const ChildStreams streams{pairs[1], pairs[1], STDERR_FILENO};
        const bool started = spawn_child(process, command, env, -1, -1, nullptr, &streams);
        if (started && blocked) fill = pairs[1];
        else ::close(pairs[1]);
        if (!started) ::close(pairs[0]);
        check(started, "spawn private test server");
        io = pairs[0];
    }
    ~TestChild() {
        ::close(io);
        if (fill >= 0) ::close(fill);
        stop_child(process, 500, 2000);
    }
    bool step(SessionController& client, bool send = true) {
        const auto now = Clock::now();
        bool launched = false;
        if (send) {
            if (const auto frame = client.outgoing(); !frame.empty()) {
                const auto n = ::send(io, frame.data(), frame.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
                if (n > 0) {
                    launched = frame.size() == static_cast<std::size_t>(n) && frame.size() >= header_size &&
                        frame.substr(6, 2) == std::string_view("\0\x04", 2);
                    client.written(static_cast<std::size_t>(n), now);
                }
            }
        }
        pollfd watched{io, POLLIN, 0};
        if (::poll(&watched, 1, 10) > 0) {
            char bytes[16384];
            const auto n = ::recv(io, bytes, sizeof(bytes), MSG_DONTWAIT);
            if (n > 0) client.receive({bytes, static_cast<std::size_t>(n)}, Clock::now());
            if (n == 0 && !client.ended()) client.transport_lost(false, Clock::now());
        }
        return launched;
    }
};

void check_removed(const fs::path& dir) {
    for (const auto& entry : fs::directory_iterator(dir)) {
        check(entry.path().filename().string().rfind("xgshell-", 0) != 0, "owned runtime was left behind");
    }
}

void check_blocked_writer(TestChild& child, SessionController& client, const fs::path& dir) {
    for (const auto until = Clock::now() + 6s; !client.ended() && client.stage() < 5 && Clock::now() < until;) {
        child.step(client);
    }
    check(client.stage() == 5, "blocked writer fixture did not get a private display");
    const std::string padding(16384, 'x');
    for (;;) {
        const auto n = ::send(child.fill, padding.data(), padding.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        check(n > 0, "fill only the fixture's outgoing socket");
    }
    // Leave sockets open and unread so the server must exit via its own watchdog.
    std::optional<int> status;
    for (const auto until = Clock::now() + 5s; !status && Clock::now() < until;) {
        check(child_exit(child.process, status, nullptr), "observe blocked writer's owned child");
        if (!status) std::this_thread::sleep_for(20ms);
    }
    check(status == 1, "writer backpressure prevented bounded remote failure");
    check_removed(dir);
}

void run_live(const char* production, const char* test, std::string_view mode) {
    Scratch scratch;
    std::vector<std::pair<std::string, std::string>> env{{"XDG_RUNTIME_DIR", scratch.dir.string()}};
    const bool stall = mode == "stall";
    const bool silent = mode == "silent";
    if (stall) {
        const auto inert = scratch.dir / "Xvfb";
        std::ofstream(inert) << "#!/bin/sh\nexec /bin/sleep 120\n";
        check(::chmod(inert.c_str(), 0700) == 0, "make inert Xvfb fixture");
        env.emplace_back("PATH", scratch.dir.string() + ":/usr/bin:/bin");
    }
    const bool blocked = mode == "blocked";
    const auto command = stall || silent || blocked ? std::vector<std::string>{test, "--fixture-server"}
                                         : std::vector<std::string>{production, "--stdio-v1"};
    TestChild child(command, std::move(env), blocked);
    auto launch = request(mode == "normal" ? "/bin/sh" : "/bin/sleep");
    launch.arguments = mode == "normal" ? std::vector<std::string>{"-c", "exit 201"}
                                         : std::vector<std::string>{"120"};
    SessionController client(Role::Client, Clock::now(), {}, std::move(launch));
    if (blocked) {
        check_blocked_writer(child, client, scratch.dir);
        return;
    }
    bool stop_sent = false;
    bool launch_sent = false;
    for (const auto until = Clock::now() + 12s; !client.ended() && Clock::now() < until;) {
        const bool drop_writes = (silent || stall) && launch_sent;
        launch_sent = child.step(client, !drop_writes) || launch_sent;
        if (mode == "stop" && client.stage() == 5 && !stop_sent) {
            check(client.request_stop(1, Clock::now()), "cancel real private display");
            stop_sent = true;
        }
    }
    check(client.ended() && client.exit() && client.exit()->cleanup_complete, "live session did not confirm cleanup");
    if (mode == "normal") {
        check(client.stage() == 5 && !client.started() && client.exit()->kind == RemoteExitKind::Normal &&
              client.exit()->result == 201, "app exit code or first-content fence");
    } else if (mode == "stop") {
        check(stop_sent && client.exit()->kind == RemoteExitKind::Stopped, "explicit stop result");
    } else {
        check(client.peer_error() && client.peer_error()->code == 9 && client.exit()->kind == RemoteExitKind::Failure,
              "peer silence did not trigger real remote cleanup");
        check(!stall || client.stage() == 0, "stalled Xvfb should never reach display ready");
        check(!silent || client.stage() == 5, "peer-silence fixture did not reach a running application");
    }
    check_removed(scratch.dir);
}

void run_network(const char* config, const char* alias, std::string_view mode) {
    const auto start = Clock::now();
    SshResult result;
    auto channel = SshChannel::open(alias, start + 8s, result, config);
    check(channel && result.status == SshStatus::Ok, result.detail);
    auto launch = request(mode == "normal" ? "/bin/sh" : "/bin/sleep");
    launch.arguments = mode == "normal" ? std::vector<std::string>{"-c", "exit 201"}
                                         : std::vector<std::string>{"120"};
    SessionTiming timing;
    if (mode == "first-timeout") timing.first_content = 100ms;
    SessionController client(Role::Client, start, timing, std::move(launch));
    bool stopped = false;
    for (const auto until = start + 12s; !client.ended() && Clock::now() < until;) {
        advance_client(*channel, client, Clock::now());
        if (mode == "stop" && client.stage() == 5 && !stopped) {
            check(client.request_stop(1, Clock::now()), "send STOP over real SSH");
            stopped = true;
        }
        std::this_thread::sleep_for(2ms);
    }
    check(client.stage() == 5 && client.ended() && client.local_cleanup_complete() == true && !client.started(),
          "client session or local SSH cleanup failed");
    if (mode == "first-timeout") {
        check(client.failure() == SessionFailure::FirstContentTimeout, "SSH first-content deadline");
    } else {
        check(client.exit() && client.exit()->cleanup_complete, "missing remote cleanup outcome over SSH");
        if (mode == "stop") check(stopped && client.exit()->kind == RemoteExitKind::Stopped, "SSH STOP outcome");
        else check(client.exit()->kind == RemoteExitKind::Normal && client.exit()->result == 201 &&
                   client.failure() == SessionFailure::Remote, "remote app exit was confused with startup");
    }
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--readiness-probe-v1") {
            return run_readiness_probe(argv[2]);
        }
        if (argc == 2 && std::string_view(argv[1]) == "--fixture-server") {
            auto timing = quick_timing();
            timing.ping_interval = 1s;
            timing.pong_deadline = 1s;
            return run_controlled_stdio_session(timing);
        }
        if (argc == 4 && std::string_view(argv[1]) == "--live") {
            run_live(argv[2], argv[0], argv[3]);
        } else if (argc == 5 && std::string_view(argv[1]) == "--network") {
            run_network(argv[2], argv[3], argv[4]);
        } else {
            local_timers();
            watchdogs();
            terminal_controls_keep_queue_capacity();
            terminal_results();
            grace_after_accepted_content();
        }
    } catch (const std::exception& failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
