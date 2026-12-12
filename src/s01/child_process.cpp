#include "child_process.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <spawn.h>
#include <sstream>
#include <string_view>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace xgshell::s01 {
namespace {

using Clock = std::chrono::steady_clock;

bool fail(std::string* error, const std::string& action, int code) {
    if (error) *error = action + ": " + std::strerror(code);
    return false;
}

struct SpawnActions {
    posix_spawn_file_actions_t value;
    const int result = posix_spawn_file_actions_init(&value);
    ~SpawnActions() { if (result == 0) posix_spawn_file_actions_destroy(&value); }
};

struct SpawnAttributes {
    posix_spawnattr_t value;
    const int result = posix_spawnattr_init(&value);
    ~SpawnAttributes() { if (result == 0) posix_spawnattr_destroy(&value); }
};

std::vector<char*> pointers(std::vector<std::string>& strings) {
    std::vector<char*> result;
    result.reserve(strings.size() + 1);
    for (auto& value : strings) result.push_back(value.data());
    result.push_back(nullptr);
    return result;
}

bool wait_info(pid_t pid, siginfo_t& info, std::string* error) {
    int result;
    do {
        info = {};
        result = ::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT);
    } while (result < 0 && errno == EINTR);
    return result == 0 || fail(error, "observe owned child", errno);
}

struct ProcessStat {
    char state = 0;
    pid_t group = -1;
    pid_t session = -1;
    std::uint64_t start = 0;
};

ProcessStat proc_stat(const std::filesystem::path& path) {
    ProcessStat result;
    std::ifstream input(path / "stat");
    std::string line;
    if (!std::getline(input, line)) return result;
    const auto end = line.rfind(") ");
    if (end == std::string::npos) return result;
    std::istringstream fields(line.substr(end + 2));
    pid_t parent = 0;
    if (!(fields >> result.state >> parent >> result.group >> result.session)) return {};
    std::string ignored;
    for (int i = 7; i <= 21; ++i) fields >> ignored;
    fields >> result.start;
    return result;
}

// Only inspect membership of the still-pinned private group. Other processes
// are never signaled or reaped based on this snapshot.
bool group_has_live_members(pid_t group, std::error_code& error) {
    const std::filesystem::directory_iterator end;
    for (std::filesystem::directory_iterator it("/proc", error); !error && it != end;
         it.increment(error)) {
        const auto name = it->path().filename().string();
        if (name.empty() || name.front() < '0' || name.front() > '9') continue;
        const auto info = proc_stat(it->path());
        if (info.group == group && info.session == group &&
            info.state != 'Z' && info.state != 'X') return true;
    }
    return false;
}

bool wait_for_exit(const OwnedProcess& child, bool group, Clock::time_point deadline,
                   std::string* error) {
    for (;;) {
        siginfo_t info{};
        if (!wait_info(child.pid, info, error)) return false;
        if (info.si_pid != 0) {
            std::error_code scan_error;
            const bool living = group && group_has_live_members(child.pgid, scan_error);
            if (scan_error) return fail(error, "inspect owned group", scan_error.value());
            if (!living) return true;
        }
        if (Clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

}  // namespace

bool enable_child_reaping(std::string* error) {
    struct sigaction action{};
    if (::sigaction(SIGCHLD, nullptr, &action) < 0) return fail(error, "check SIGCHLD", errno);
    if (action.sa_handler != SIG_DFL || (action.sa_flags & SA_NOCLDWAIT)) {
        return fail(error, "supervisor requires exclusive child reaping", EINVAL);
    }
    return ::prctl(PR_SET_CHILD_SUBREAPER, 1L, 0L, 0L, 0L) == 0 ||
           fail(error, "enable orphan child reaping", errno);
}

bool spawn_child(OwnedProcess& child, const std::vector<std::string>& argv,
                 const std::vector<std::pair<std::string, std::string>>& environment,
                 int log_fd, int display_fd, std::string* error, const ChildStreams* streams) {
    if (argv.empty() || argv.front().empty()) return fail(error, "empty child command", EINVAL);
    SpawnActions actions;
    SpawnAttributes attributes;
    if (actions.result != 0) return fail(error, "initialize child file actions", actions.result);
    if (attributes.result != 0) return fail(error, "initialize child attributes", attributes.result);
    auto& file = actions.value;
    auto& attr = attributes.value;

    sigset_t mask, defaults;
    ::sigemptyset(&mask);
    ::sigfillset(&defaults);
    int result = posix_spawnattr_setsigmask(&attr, &mask);
    if (result == 0) result = posix_spawnattr_setsigdefault(&attr, &defaults);
    const bool private_session = !streams || !streams->inherit_terminal;
    if (result == 0) result = posix_spawnattr_setflags(
        &attr, (private_session ? POSIX_SPAWN_SETSID : 0) | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    if (result == 0) result = streams
        ? posix_spawn_file_actions_adddup2(&file, streams->input, 0)
        : posix_spawn_file_actions_addopen(&file, 0, "/dev/null", O_RDONLY, 0);
    if (result == 0) result = streams
        ? posix_spawn_file_actions_adddup2(&file, streams->output, 1)
        : log_fd < 0
        ? posix_spawn_file_actions_addopen(&file, 1, "/dev/null", O_WRONLY, 0)
        : posix_spawn_file_actions_adddup2(&file, log_fd, 1);
    if (result == 0) result = posix_spawn_file_actions_adddup2(&file, streams ? streams->diagnostics : 1, 2);
    if (result == 0 && display_fd >= 0) {
        result = posix_spawn_file_actions_adddup2(&file, display_fd, 3);
    }
    if (result == 0) {
        result = posix_spawn_file_actions_addclosefrom_np(&file, display_fd < 0 ? 3 : 4);
    }
    if (result != 0) return fail(error, "configure child launch", result);

    auto args = argv;
    auto args_ptr = pointers(args);
    std::vector<std::string> env;
    for (char** entry = environ; *entry; ++entry) {
        const std::string_view value(*entry);
        const auto name = value.substr(0, value.find('='));
        bool overridden = false;
        for (const auto& item : environment) {
            if (name == item.first) overridden = true;
        }
        if (!overridden) env.emplace_back(value);
    }
    for (const auto& [name, value] : environment) env.push_back(name + "=" + value);
    auto env_ptr = pointers(env);
    pid_t pid = -1;
    result = posix_spawnp(&pid, args_ptr.front(), &file, &attr, args_ptr.data(), env_ptr.data());
    if (result != 0) return fail(error, "launch " + child.label, result);
    child.pid = pid;
    child.pgid = private_session ? pid : -1;
    child.private_group = (streams || child.kind == ProcessKind::LocalWorker) && private_session;
    child.start_time_ticks = proc_stat("/proc/" + std::to_string(pid)).start;
    return true;
}

bool child_exit(const OwnedProcess& child, std::optional<int>& status, std::string* error) {
    std::optional<ApplicationExit> observed;
    status.reset();
    if (!child_outcome(child, observed, error)) return false;
    if (observed) status = observed->signaled ? 128 + observed->status : observed->status;
    return true;
}

std::optional<bool> application_group_empty(const OwnedProcess& leader) {
    if (leader.kind != ProcessKind::ApplicationGroup || leader.reaped ||
        leader.pid <= 0 || leader.pgid != leader.pid) return {};
    std::error_code error;
    const bool living = group_has_live_members(leader.pgid, error);
    if (error) return {};
    return !living;
}

bool child_outcome(const OwnedProcess& child, std::optional<ApplicationExit>& status, std::string* error) {
    siginfo_t info{};
    status.reset();
    if (child.reaped || child.pid <= 0) return fail(error, "observe owned child", ECHILD);
    if (!wait_info(child.pid, info, error)) return false;
    if (info.si_pid != 0) {
        status = ApplicationExit{info.si_status, info.si_code != CLD_EXITED};
    }
    return true;
}

std::optional<StopIssue> stop_child(OwnedProcess& child, unsigned term_ms, unsigned kill_ms) {
    if (child.cleanup_complete) return {};
    const auto issue = [&child](StopFailure reason, const std::string& message) {
        return StopIssue{child.kind, reason, child.label + ": " + message};
    };
    const bool group = child.kind == ProcessKind::ApplicationGroup || child.private_group;
    const bool foreground_ssh = child.kind == ProcessKind::Ssh && !group && child.pgid == -1;
    if (child.pid <= 0 || (!foreground_ssh && child.pgid != child.pid)) {
        return issue(StopFailure::OwnershipLost, "invalid child identity");
    }
    if (!child.reaped) {
        siginfo_t info{};
        std::string error;
        if (!wait_info(child.pid, info, &error)) return issue(StopFailure::OwnershipLost, error);
        // Keep the leader waitable until the last signal. Its PID cannot be
        // reused during TERM/KILL even if the application exits first.
        const pid_t target = group ? -child.pgid : child.pid;
        if (::kill(target, SIGTERM) < 0 && errno != ESRCH) {
            return issue(StopFailure::SignalFailed, std::strerror(errno));
        }
        if (!wait_for_exit(child, group, Clock::now() + std::chrono::milliseconds(term_ms), &error)) {
            if (!error.empty()) return issue(StopFailure::OwnershipLost, error);
            if (::kill(target, SIGKILL) < 0 && errno != ESRCH) {
                return issue(StopFailure::SignalFailed, std::strerror(errno));
            }
            if (!wait_for_exit(child, group, Clock::now() + std::chrono::milliseconds(kill_ms), &error)) {
                return error.empty() ? issue(StopFailure::TimedOut, "processes remained after SIGKILL")
                                     : issue(StopFailure::OwnershipLost, error);
            }
        }
        pid_t waited;
        do {
            waited = ::waitpid(child.pid, nullptr, WNOHANG);
        } while (waited < 0 && errno == EINTR);
        if (waited != child.pid) return issue(StopFailure::ReapFailed, "could not reap leader");
        child.reaped = true;
    }

    if (group) {
        const auto deadline = Clock::now() + std::chrono::milliseconds(kill_ms);
        // Drain adopted children by group. No signals are sent after the
        // leader is reaped, even if a child appeared during the final scan.
        for (;;) {
            const pid_t waited = ::waitpid(-child.pgid, nullptr, WNOHANG);
            if (waited < 0 && errno == ECHILD) break;
            if (waited < 0 && errno != EINTR) return issue(StopFailure::ReapFailed, std::strerror(errno));
            if (Clock::now() >= deadline) return issue(StopFailure::TimedOut, "group not fully reaped");
            if (waited == 0) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    child.cleanup_complete = true;
    return {};
}

}  // namespace xgshell::s01
