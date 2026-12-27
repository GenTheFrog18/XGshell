#include "client/local_worker.hpp"
#include "common/host_quota.hpp"

#include "protocol/bytes.hpp"

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace xgshell::client {
namespace {

using namespace std::chrono_literals;
using common::HostQuota;
using common::local_quota_mib;
using protocol::append;
using protocol::Reader;
using transport::SshChannel;
using transport::SshResult;
using transport::SshStatus;

volatile std::sig_atomic_t stop_signal = 0;
void interrupt(int) { stop_signal = 1; }

bool install_handlers() {
    struct sigaction ignore{};
    ::sigemptyset(&ignore.sa_mask);
    ignore.sa_handler = SIG_IGN;
    if (::sigaction(SIGPIPE, &ignore, nullptr) != 0) return false;
    struct sigaction action{};
    ::sigemptyset(&action.sa_mask);
    action.sa_handler = interrupt;
    for (int signal : {SIGTERM, SIGINT, SIGHUP}) {
        if (::sigaction(signal, &action, nullptr) != 0) return false;
    }
    return true;
}

Message startup(const SessionId& id, bool success, std::uint16_t code = 0, std::string_view detail = {}) {
    Message result{Kind::StartupResult, id_body(id)};
    append(result.body, static_cast<std::uint8_t>(success ? 0 : 1));
    append(result.body, code);
    append(result.body, static_cast<std::uint16_t>(detail.size()));
    result.body.append(detail);
    return result;
}

Message status(const SessionId& id, unsigned stage, bool attached) {
    Message result{Kind::Status, id_body(id)};
    append(result.body, static_cast<std::uint16_t>(stage));
    append(result.body, static_cast<std::uint8_t>(attached));
    return result;
}

Message rejection(std::uint16_t reason, std::string_view detail) {
    Message result{Kind::Reject, {}};
    append(result.body, reason);
    append(result.body, static_cast<std::uint16_t>(detail.size()));
    result.body.append(detail);
    return result;
}

Message terminal(const SessionId& id, const WorkerState& state) {
    Message result{Kind::SessionEnded, id_body(id)};
    append(result.body, state.stop_request);
    append(result.body, static_cast<std::uint16_t>(state.exit.kind));
    append(result.body, static_cast<std::uint32_t>(state.exit.result));
    append(result.body, static_cast<std::uint8_t>(state.exit.cleanup_complete ? 0 : 1));
    append(result.body, std::uint8_t{0});
    return result;
}

Message diagnostic(std::string_view text) {
    Message result{Kind::Diagnostic, {}};
    append(result.body, std::uint8_t{1});
    append(result.body, static_cast<std::uint16_t>(text.size()));
    result.body.append(text);
    return result;
}

struct Request {
    Connection connection;
    Deadline due;
    bool replied = false;
    std::shared_ptr<DamageRequest> damage{};
};

struct Stop { unsigned reason; bool disconnected; };

std::optional<Stop> read_stop(Connection& connection, const SessionId& id) {
    Message message{};
    const auto input = connection.receive(message);
    if (input == Progress::Wait) return {};
    if (input != Progress::Ready) return Stop{2, true};
    if (message.kind != Kind::Terminate || !matches_id(message.body, id)) return Stop{4, true};
    Reader reader(std::string_view(message.body).substr(id.size()));
    return Stop{reader.u16(), false};
}


}  // namespace

int serve_worker(Connection launcher, const LaunchOptions& launch, WorkerBackend& backend) {
    Directory directory;
    Fd listener;
    std::optional<Connection> initial(std::move(launcher)), attached;
    std::vector<Request> requests;
    requests.reserve(8);
    bool startup_queued = false, startup_ok = false, published = false;
    bool attachment_active = false, stop_requested = false, terminal_queued = false;
    bool cleanup_complete = false;
    std::optional<Deadline> flush_due, attach_due, startup_flush_due;
    const auto stop = [&](unsigned reason, Deadline now) {
        if (!stop_requested) {
            backend.stop(reason, now);
            stop_requested = true;
        }
    };

    for (;;) {
        const auto now = Clock::now();
        if (stop_signal) stop(2, now);
        const auto state = backend.advance(now);
        if (initial && !terminal_queued) {
            if (const auto reason = read_stop(*initial, launch.id)) {
                stop(reason->reason, now);
                if (reason->disconnected) initial.reset();
            }
        }
        if (attached && !terminal_queued) {
            if (const auto reason = read_stop(*attached, launch.id)) {
                if (attachment_active) stop(reason->reason, now);
                if (!attachment_active || reason->disconnected) {
                    attached.reset();
                    attachment_active = false;
                }
            } else if (!attachment_active && now >= *attach_due) {
                attached.reset();
            }
        }

        if (initial && !startup_queued && (state.accepted_content || state.ended)) {
            if (state.accepted_content && !state.ended && !state.stopping && !stop_requested) {
                if (directory.open(true)) listener = directory.listen(launch.id);
                startup_ok = static_cast<bool>(listener);
                if (!startup_ok) stop(4, now);
            }
            const auto code = state.ended ? state.error : 5;
            const auto* detail = state.ended ? state.detail : "could not publish private session socket";
            startup_queued = initial->send(startup(launch.id, startup_ok, startup_ok ? 0 : code,
                                                   startup_ok ? "" : detail));
            startup_flush_due = now + 5s;
            if (!startup_queued) stop(4, now);
        }

        if (state.ended && !terminal_queued) {
            terminal_queued = true;
            listener.reset();
            requests.clear();
            auto outcome = state;
            if (!directory.remove()) outcome.exit.cleanup_complete = false;
            cleanup_complete = outcome.exit.cleanup_complete;
            if (initial && !launch.detach && startup_ok) initial->send(terminal(launch.id, outcome));
            if (attached && attachment_active) attached->send(terminal(launch.id, outcome));
            flush_due = now + 500ms;
        }

        if (initial) {
            if (startup_flush_due && !published && now >= *startup_flush_due) {
                stop(2, now);
                initial.reset();
            }
        }
        if (!terminal_queued && launch.request.debug && !state.diagnostic.empty()) {
            // Drop optional debug lines under backpressure to protect startup and exit frames.
            if (initial && !initial->pending()) initial->send(diagnostic(state.diagnostic));
            if (attached && attachment_active && !attached->pending()) {
                attached->send(diagnostic(state.diagnostic));
            }
        }
        if (initial) {
            const auto wrote = initial->flush();
            if (wrote == Progress::Closed) {
                if (!state.ended && (!launch.detach || !published)) stop(2, now);
                initial.reset();
            } else if (!initial->pending() && startup_queued && !published && startup_ok) {
                published = true;
                if (launch.detach) initial.reset();
            }
        }
        if (attached) {
            const auto wrote = attached->flush();
            if (wrote == Progress::Closed) {
                if (attachment_active && !state.ended) stop(2, now);
                attachment_active = false;
                attached.reset();
            } else if (!attached->pending()) {
                attachment_active = true;
            }
        }
        if (flush_due && (now >= *flush_due || ((!initial || !initial->pending()) &&
                                                (!attached || !attached->pending())))) {
            return cleanup_complete ? 0 : 1;
        }

        if (!state.ended && listener && requests.size() < 8) {
            if (auto peer = directory.accept(listener.get())) {
                requests.push_back({Connection(std::move(peer), false), now + 5s});
            }
        }
        for (auto it = requests.begin(); it != requests.end();) {
            if (now >= it->due) {
                it = requests.erase(it);
                continue;
            }
            if (it->damage) {
                auto result = it->damage->result.load();
                if (result == DamageRequest::Pending) { ++it; continue; }
                if (result == DamageRequest::Applied)
                    it->connection.send({Kind::DamageV1, id_body(launch.id) + char(it->damage->visible)});
                else it->connection.send(rejection(2, "overlay unavailable"));
                it->damage.reset();
                it->replied = true;
            }
            if (!it->replied) {
                Message message{};
                const auto input = it->connection.receive(message);
                if (input == Progress::Closed || input == Progress::Invalid) {
                    it = requests.erase(it);
                    continue;
                }
                if (input == Progress::Ready) {
                    if (!matches_id(message.body, launch.id)) {
                        it->connection.send(rejection(1, "unknown session"));
                    } else if (it->connection.buffered() ||
                               (message.kind != Kind::StatusQuery && message.kind != Kind::StatsQuery &&
                                message.kind != Kind::SetDamageV1 && message.kind != Kind::MonitorQueryV1 && message.kind != Kind::Attach)) {
                        it->connection.send(rejection(5, "one initial request is required"));
                    } else if (!published) {
                        it->connection.send(rejection(2, "session startup is pending"));
                    } else if (message.kind == Kind::SetDamageV1) {
                        auto request = std::make_shared<DamageRequest>();
                        request->visible = message.body.back() != 0;
                        request->due = now + 500ms;
                        if (!stop_requested && !state.stopping && backend.set_damage(request)) {
                            it->damage = std::move(request);
                            ++it;
                            continue;
                        }
                        it->connection.send(rejection(2, "overlay unavailable"));
                    } else if (message.kind == Kind::MonitorQueryV1) {
                        if (auto stats = backend.monitor_stats()) it->connection.send(monitor_reply(launch.id,*stats));
                        else it->connection.send(rejection(5,"monitor extension unavailable"));
                    } else if (message.kind == Kind::StatsQuery) {
                        it->connection.send(stats_reply(launch.id, backend.statistics()));
                    } else if (message.kind == Kind::StatusQuery) {
                        it->connection.send(status(launch.id, state.stage, attachment_active || initial.has_value()));
                    } else if (!launch.detach || initial || attached || stop_requested || state.stopping) {
                        it->connection.send(rejection(2, "session is already attached or stopping"));
                    } else {
                        it->connection.send({Kind::Accept, id_body(launch.id)});
                        it->connection.send(status(launch.id, state.stage, true));
                        attached.emplace(std::move(it->connection));
                        attach_due = now + 10s;
                        it = requests.erase(it);
                        continue;
                    }
                    it->replied = true;
                }
            }
            if (it->replied && it->connection.flush() != Progress::Wait) it = requests.erase(it);
            else ++it;
        }
        std::vector<pollfd> watch;
        watch.reserve(12);
        const int wake = backend.wake_fd();
        if (wake >= 0) watch.push_back({wake, POLLIN, 0});
        if (initial) watch.push_back({initial->fd(), static_cast<short>(POLLIN | (initial->pending() ? POLLOUT : 0)), 0});
        if (attached) watch.push_back({attached->fd(), static_cast<short>(POLLIN | (attached->pending() ? POLLOUT : 0)), 0});
        if (!state.ended && listener && requests.size() < 8) watch.push_back({listener.get(), POLLIN, 0});
        for (const auto& req : requests) {
            if (req.damage) continue;
            watch.push_back({req.connection.fd(),
                             static_cast<short>(req.replied ? POLLOUT : POLLIN), 0});
        }
        if (!watch.empty()) {
            const int ready = ::poll(watch.data(), static_cast<nfds_t>(watch.size()), 20);
            if (ready > 0 && wake >= 0 && (watch.front().revents & POLLIN)) backend.drain_wake();
        } else {
            std::this_thread::sleep_for(10ms);
        }
    }
}

int worker_main(int fd, const std::string& config) {
    ::umask(0077);
    Fd inherited(fd);
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 || !trusted_peer(fd, ::geteuid()) || !install_handlers()) return 1;
    // Require an unnamed socketpair so external pathname sockets cannot attach here.
    sockaddr_storage here{}, there{};
    socklen_t local_size = sizeof(here), peer_size = sizeof(there);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&here), &local_size) != 0 ||
        ::getpeername(fd, reinterpret_cast<sockaddr*>(&there), &peer_size) != 0 ||
        here.ss_family != AF_UNIX || there.ss_family != AF_UNIX ||
        local_size != sizeof(sa_family_t) || peer_size != sizeof(sa_family_t)) return 1;
    const auto begin = Clock::now();
    LaunchOptions launch;
    if (!receive_launch(fd, launch, begin + 5s)) return 1;
    Connection launcher(std::move(inherited), false);
    const HostQuota quota(local_quota_mib);
    if (!quota) {
        launcher.send(startup(launch.id, false, 5, "local host resource budget unavailable"));
        flush_until(launcher, Clock::now() + 500ms);
        return 1;
    }
    SshResult ssh;
    const auto canceled = [&] {
        pollfd watch{fd, POLLIN, 0};
        return stop_signal || ::poll(&watch, 1, 0) > 0;
    };
    auto channel = SshChannel::open(launch.destination, begin + (launch.timing.wait_forever
                                        ? launch.timing.bootstrap : launch.timing.ssh_start), ssh, config, canceled);
    if (!channel) {
        launcher.send(startup(launch.id, false, ssh.status == SshStatus::Timeout ? 9 : 8, ssh.detail));
        flush_until(launcher, Clock::now() + 500ms);
        return 1;
    }
    if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) {
        launcher.send(startup(launch.id, false, 6, "local DISPLAY or WAYLAND_DISPLAY is unavailable"));
        flush_until(launcher, Clock::now() + 500ms);
        return 1;
    }
    return run_graphical_worker(std::move(launcher), launch, std::move(channel), begin, config);
}

}  // namespace xgshell::client
