#include "xgshell/s01/session_controller.hpp"
#include "xgshell/s01/session_supervisor.hpp"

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
#include <thread>
#include <unistd.h>

namespace xgshell::s01 {
namespace {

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
        const auto flags = ::fcntl(fd, F_GETFL);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) return false;
    }
    return true;
}

std::optional<SessionResources> private_resources() {
    std::array<unsigned char, 16> random{};
    if (::getrandom(random.data(), random.size(), GRND_NONBLOCK) != static_cast<ssize_t>(random.size())) {
        return std::nullopt;
    }
    std::string leaf = "xgshell-";
    constexpr char hex[] = "0123456789abcdef";
    for (const auto byte : random) {
        leaf.push_back(hex[byte >> 4]);
        leaf.push_back(hex[byte & 15]);
    }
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
    ~RuntimeOwner() {
        cancel();
        if (worker_.joinable()) worker_.join();
    }
    void start(protocol::LaunchRequest launch) {
        worker_ = std::thread([this, launch = std::move(launch)] { run(launch); });
    }
    void cancel() { canceled_ = true; }
    unsigned stage() const { return stage_.load(); }
    const RuntimeResult* result() const { return finished_.load() ? &result_ : nullptr; }
    bool started() const { return worker_.joinable(); }

private:
    void supervise(SessionSupervisor& supervisor, const protocol::LaunchRequest& launch) {
        const auto canceled = [&] { return canceled_.load(); };
        if (!supervisor.start_xvfb(launch.width, launch.height, 24, nullptr, canceled) ||
            !supervisor.check_readiness(false, canceled) || canceled() ||
            !supervisor.start_openbox(nullptr) || !supervisor.check_readiness(true, canceled)) {
            result_.error_stage = 3;
            result_.error_code = 6;
            return;
        }
        stage_ = 3;
        if (canceled()) return;
        std::vector<std::string> argv{launch.executable};
        argv.insert(argv.end(), launch.arguments.begin(), launch.arguments.end());
        if (!supervisor.launch_application(argv, nullptr)) {
            result_.error_stage = 4;
            result_.error_code = 7;
            return;
        }
        stage_ = 5; // The protocol owner publishes both ordered stages.
        while (!canceled()) {
            std::optional<ApplicationExit> application;
            if (!display_alive(supervisor)) {
                result_.error_stage = 5;
                result_.error_code = 6;
                return;
            }
            if (!supervisor.application_outcome(application)) {
                result_.error_stage = 7;
                result_.error_code = 12;
                return;
            }
            if (application) {
                result_.exit = {RemoteExitKind::Normal,
                                application->signaled ? -application->status : application->status, true};
                return;
            }
            std::this_thread::sleep_for(20ms);
        }
    }

    void run(const protocol::LaunchRequest& launch) {
        std::unique_ptr<SessionSupervisor> supervisor;
        try {
            auto resources = private_resources();
            if (resources) {
                supervisor = std::make_unique<SessionSupervisor>(std::move(*resources));
                supervise(*supervisor, launch);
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
        if (supervisor) {
            try {
                result_.exit.cleanup_complete =
                    supervisor->stop_ordered().complete && supervisor->cleanup_owned_files();
            } catch (...) {
                result_.exit.cleanup_complete = false;
            }
        }
        finished_ = true;
    }

    std::atomic<bool> canceled_{false}, finished_{false};
    std::atomic<unsigned> stage_{2};
    RuntimeResult result_;
    std::thread worker_;
};

void publish_progress(RuntimeOwner& runtime, SessionController& peer, Deadline now) {
    const unsigned current = runtime.stage();
    while (!peer.stopping() && !peer.ended() && current >= 3 && peer.stage() < current) {
        if (!peer.report_stage(peer.stage() == 0 ? 3 : peer.stage() + 1, now)) break;
    }
    if (const auto* result = runtime.result(); result && !peer.ended()) {
        if (result->error_code && !peer.stopping()) peer.report_error(result->error_stage, result->error_code, now);
        auto exit = result->exit;
        if (peer.failure() != SessionFailure::None) exit = {RemoteExitKind::Failure, 0, exit.cleanup_complete};
        peer.report_exit(exit, now);
    }
}

}  // namespace

int run_controlled_stdio_session(SessionTiming timing) {
    if (!configure_stdio()) return 1;
    SessionController peer(protocol::Role::Server, Clock::now(), timing);
    RuntimeOwner runtime;
    bool input_open = true, output_open = true;
    std::optional<Deadline> final_flush;

    for (;;) {
        const auto now = Clock::now();
        peer.tick(now);
        if (interrupted && input_open) {
            input_open = false;
            peer.transport_lost(output_open, now);
        }
        if (peer.stopping() || peer.ended()) {
            runtime.cancel();
            if (!peer.ended() && !runtime.started()) {
                const auto kind = peer.failure() == SessionFailure::None ? RemoteExitKind::Stopped : RemoteExitKind::Failure;
                peer.report_exit({kind, 0, true}, now);
            }
        } else if (peer.launch() && !runtime.started()) {
            try {
                runtime.start(*peer.launch());
            } catch (...) {
                peer.report_error(3, 12, now);
                peer.report_exit({RemoteExitKind::Failure, 0, true}, now);
            }
        }
        publish_progress(runtime, peer, now);
        if (peer.ended()) {
            if (!final_flush) final_flush = now + 500ms;
            if ((!runtime.started() || runtime.result()) &&
                (!output_open || peer.outgoing().empty() || now >= *final_flush)) break;
        }

        pollfd fds[] = {{input_open && !peer.ended() ? STDIN_FILENO : -1, POLLIN, 0},
                        {output_open && !peer.outgoing().empty() ? STDOUT_FILENO : -1, POLLOUT, 0}};
        const auto ready = ::poll(fds, 2, 20);
        if (ready < 0 && errno != EINTR) {
            input_open = output_open = false;
            peer.transport_lost(false, Clock::now());
        }
        if (fds[0].revents) {
            char bytes[16384];
            const auto count = ::read(STDIN_FILENO, bytes, sizeof(bytes));
            if (count > 0) peer.receive({bytes, static_cast<std::size_t>(count)}, Clock::now());
            else if (count == 0 || (errno != EAGAIN && errno != EINTR)) {
                input_open = false;
                peer.transport_lost(output_open, Clock::now());
            }
        }
        if (fds[1].revents && !peer.outgoing().empty()) {
            const auto bytes = peer.outgoing();
            const auto count = ::write(STDOUT_FILENO, bytes.data(), bytes.size());
            if (count > 0) peer.written(static_cast<std::size_t>(count), Clock::now());
            else if (count == 0 || (errno != EAGAIN && errno != EINTR)) {
                output_open = false;
                peer.transport_lost(false, Clock::now());
            }
        }
    }

    const auto* result = runtime.result();
    return result && result->exit.cleanup_complete && result->exit.kind != RemoteExitKind::Failure &&
           peer.failure() == SessionFailure::None ? 0 : 1;
}

}  // namespace xgshell::s01
