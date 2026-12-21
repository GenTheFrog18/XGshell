#include "common/child_process.hpp"
#include "common/posix_utils.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <spawn.h>
#include <string_view>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace xgshell::common {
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
    const auto stat_path = path / "stat";
    UniqueFd fd(::open(stat_path.c_str(), O_RDONLY | O_CLOEXEC));
    if (!fd) return result;
    std::array<char, 1024> buf{};
    const auto n = ::read(fd.get(), buf.data(), buf.size());
    if (n <= 0) return result;
    const std::string_view line(buf.data(), static_cast<std::size_t>(n));
    const auto end = line.rfind(") ");
    if (end == std::string_view::npos || end + 2 >= line.size()) return result;
    auto rest = line.substr(end + 2);
    auto next_field = [&]() -> std::string_view {
        while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
        const auto sep = rest.find(' ');
        const auto token = sep == std::string_view::npos ? rest : rest.substr(0, sep);
        rest = sep == std::string_view::npos ? std::string_view{} : rest.substr(sep + 1);
        return token;
    };
    const auto parse_i64 = [](std::string_view token, std::int64_t& out) {
        if (token.empty()) return false;
        const auto res = std::from_chars(token.data(), token.data() + token.size(), out);
        return res.ec == std::errc{} && res.ptr == token.data() + token.size();
    };
    const auto state_tok = next_field();
    std::int64_t parent = 0, group = 0, session = 0;
    if (state_tok.size() != 1 || !parse_i64(next_field(), parent) ||
        !parse_i64(next_field(), group) || !parse_i64(next_field(), session)) return {};
    result.state = state_tok.front();
    result.group = static_cast<pid_t>(group);
    result.session = static_cast<pid_t>(session);
    for (int i = 7; i <= 21; ++i) (void)next_field();
    const auto start_tok = next_field();
    if (!start_tok.empty()) {
        std::uint64_t ticks = 0;
        const auto res = std::from_chars(start_tok.data(), start_tok.data() + start_tok.size(), ticks);
        if (res.ec == std::errc{} && res.ptr == start_tok.data() + start_tok.size()) result.start = ticks;
    }
    return result;
}

// Inspect only the pinned private process group and never signal or reap outside it.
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
                   int pidfd, std::string* error) {
    for (;;) {
        siginfo_t info{};
        if (!wait_info(child.pid, info, error)) return false;
        if (info.si_pid != 0) {
            std::error_code scan_error;
            const bool living = group && group_has_live_members(child.pgid, scan_error);
            if (scan_error) return fail(error, "inspect owned group", scan_error.value());
            if (!living) return true;
        }
        const auto now = Clock::now();
        if (now >= deadline) return false;
        const auto rem_ms = static_cast<int>(std::min<long long>(
            INT_MAX, std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count()));
        if (pidfd >= 0 && info.si_pid == 0) {
            // Wake instantly when the leader exits instead of sleeping in fixed intervals.
            (void)wait_pidfd(pidfd, rem_ms);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min(rem_ms, 5)));
        }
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

    // Move fds <= 3 up so dup2 does not keep CLOEXEC.
    std::vector<UniqueFd> relocated;
    const auto safe_source = [&](int fd) -> int {
        if (fd < 0 || fd > 3) return fd;
        const int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, 4);
        if (moved < 0) return -1;
        relocated.emplace_back(moved);
        return moved;
    };
    const int safe_in = streams ? safe_source(streams->input) : -1;
    const int safe_out = streams ? safe_source(streams->output) : -1;
    const int safe_err = streams ? safe_source(streams->diagnostics) : -1;
    const int safe_log = streams ? -1 : safe_source(log_fd);
    const int safe_disp = safe_source(display_fd);
    if ((streams && (safe_in < 0 || safe_out < 0 || safe_err < 0)) ||
        (!streams && log_fd >= 0 && safe_log < 0) || (display_fd >= 0 && safe_disp < 0)) {
        return fail(error, "prepare child descriptors", errno ? errno : EBADF);
    }

    sigset_t mask, defaults;
    ::sigemptyset(&mask);
    ::sigfillset(&defaults);
    int result = posix_spawnattr_setsigmask(&attr, &mask);
    if (result == 0) result = posix_spawnattr_setsigdefault(&attr, &defaults);
    const bool private_session = !streams || !streams->inherit_terminal;
    if (result == 0) result = posix_spawnattr_setflags(
        &attr, (private_session ? POSIX_SPAWN_SETSID : 0) | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    if (result == 0) result = streams
        ? posix_spawn_file_actions_adddup2(&file, safe_in, 0)
        : posix_spawn_file_actions_addopen(&file, 0, "/dev/null", O_RDONLY, 0);
    if (result == 0) result = streams
        ? posix_spawn_file_actions_adddup2(&file, safe_out, 1)
        : safe_log < 0
        ? posix_spawn_file_actions_addopen(&file, 1, "/dev/null", O_WRONLY, 0)
        : posix_spawn_file_actions_adddup2(&file, safe_log, 1);
    if (result == 0) result = posix_spawn_file_actions_adddup2(&file, streams ? safe_err : 1, 2);
    if (result == 0 && safe_disp >= 0) {
        result = posix_spawn_file_actions_adddup2(&file, safe_disp, 3);
    }
    if (result == 0) {
        result = posix_spawn_file_actions_addclosefrom_np(&file, safe_disp < 0 ? 3 : 4);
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
    // Empty override values unset inherited variables (such as WAYLAND_DISPLAY).
    for (const auto& [name, value] : environment) {
        if (!value.empty()) env.push_back(name + "=" + value);
    }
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

bool reap_child(OwnedProcess& child, int timeout_ms, std::optional<int>* status) {
    if (status) status->reset();
    if (child.reaped || child.pid <= 0) return child.reaped;
    const UniqueFd pidfd = open_pidfd(child.pid);
    const auto deadline = Clock::now() + std::chrono::milliseconds(std::max(0, timeout_ms));
    for (;;) {
        int raw = 0;
        const pid_t w = ::waitpid(child.pid, &raw, WNOHANG);
        if (w == child.pid) {
            child.reaped = true;
            child.cleanup_complete = true;
            if (status) *status = raw;
            return true;
        }
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        const auto now = Clock::now();
        if (now >= deadline) return false;
        const auto rem_ms = static_cast<int>(std::min<long long>(
            INT_MAX, std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count()));
        if (pidfd) (void)wait_pidfd(pidfd.get(), rem_ms);
        else std::this_thread::sleep_for(std::chrono::milliseconds(std::min(rem_ms, 5)));
    }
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
        const UniqueFd pidfd = info.si_pid == 0 ? open_pidfd(child.pid) : UniqueFd{};
        bool already_gone = false;
        if (info.si_pid != 0) {
            std::error_code scan_err;
            already_gone = !group || !group_has_live_members(child.pgid, scan_err);
        }
        if (!already_gone) {
            // Keep leader unreaped until signals finish so the OS cannot reuse its PID.
            const pid_t target = group ? -child.pgid : child.pid;
            if (::kill(target, SIGTERM) < 0 && errno != ESRCH) {
                return issue(StopFailure::SignalFailed, std::strerror(errno));
            }
            if (!wait_for_exit(child, group, Clock::now() + std::chrono::milliseconds(term_ms), pidfd.get(), &error)) {
                if (!error.empty()) return issue(StopFailure::OwnershipLost, error);
                if (::kill(target, SIGKILL) < 0 && errno != ESRCH) {
                    return issue(StopFailure::SignalFailed, std::strerror(errno));
                }
                if (!wait_for_exit(child, group, Clock::now() + std::chrono::milliseconds(kill_ms), pidfd.get(), &error)) {
                    return error.empty() ? issue(StopFailure::TimedOut, "processes remained after SIGKILL")
                                         : issue(StopFailure::OwnershipLost, error);
                }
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
        // Reap remaining group members without sending signals after leader reap.
        for (;;) {
            const pid_t waited = ::waitpid(-child.pgid, nullptr, WNOHANG);
            if (waited < 0 && errno == ECHILD) break;
            if (waited < 0 && errno != EINTR) return issue(StopFailure::ReapFailed, std::strerror(errno));
            if (Clock::now() >= deadline) return issue(StopFailure::TimedOut, "group not fully reaped");
            if (waited == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    child.cleanup_complete = true;
    return {};
}

}  // namespace xgshell::common
