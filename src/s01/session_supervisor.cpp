#include "xgshell/s01/session_supervisor.hpp"
#include "session_runtime.hpp"

#include <X11/Xatom.h>
#include <X11/Xlib.h>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <cstring>
#include <fstream>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <utility>
#include <unistd.h>

#include <chrono>
#include <thread>

namespace xgshell::s01 {
namespace {

bool read_proc_stat(pid_t pid, pid_t* pgid, std::uint64_t* start_time,
                    std::string* error) {
    std::ifstream input("/proc/" + std::to_string(pid) + "/stat");
    if (!input) {
        if (error) *error = "cannot read process stat: " + std::string(std::strerror(errno));
        return false;
    }

    // The command name is enclosed in parentheses and may contain spaces.
    std::string line;
    std::getline(input, line);
    const std::size_t closing = line.rfind(") ");
    if (closing == std::string::npos) {
        if (error) *error = "malformed /proc/<pid>/stat";
        return false;
    }
    std::istringstream fields(line.substr(closing + 2));
    char state = 0;
    pid_t parent = 0;
    pid_t session = 0;
    if (!(fields >> state >> parent >> *pgid >> session)) {
        if (error) *error = "missing process-group fields";
        return false;
    }
    if (state == 'Z') {
        if (error) *error = "process is a zombie";
        return false;
    }
    // Field 22 is starttime. Four fields were consumed from field 3 onward;
    // skip fields 7 through 21, then read field 22.
    unsigned long long ignored = 0;
    for (int field = 7; field <= 21; ++field) {
        if (!(fields >> ignored)) {
            if (error) *error = "missing process start-time field";
            return false;
        }
    }
    unsigned long long ticks = 0;
    if (!(fields >> ticks)) {
        if (error) *error = "missing process start-time value";
        return false;
    }
    *start_time = static_cast<std::uint64_t>(ticks);
    return true;
}

bool pid_is_alive(pid_t pid) {
    if (pid <= 0) return false;
    if (::kill(pid, 0) == 0) return true;
    return errno == EPERM;
}

bool group_is_alive(pid_t pgid) {
    if (pgid <= 0) return false;
    if (::kill(-pgid, 0) == 0) return true;
    return errno == EPERM;
}

void redirect_log_or_null(int log_fd) {
    const int fd = log_fd >= 0 ? log_fd : ::open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (fd < 0) _exit(126);
    if (::dup2(fd, STDOUT_FILENO) < 0 || ::dup2(fd, STDERR_FILENO) < 0) _exit(126);
    if (fd > STDERR_FILENO) {
        ::close(fd);
    } else if (::fcntl(fd, F_SETFD, 0) != 0) {
        _exit(126);
    }
}

class ScopedEnvironment {
public:
    ScopedEnvironment(const char* name, const std::string& value)
        : name_(name) {
        const char* old = std::getenv(name);
        if (old) {
            had_old_ = true;
            old_value_ = old;
        }
        ::setenv(name, value.c_str(), 1);
    }
    ~ScopedEnvironment() {
        if (had_old_) ::setenv(name_.c_str(), old_value_.c_str(), 1);
        else ::unsetenv(name_.c_str());
    }
private:
    std::string name_;
    std::string old_value_;
    bool had_old_ = false;
};

bool wm_properties_ready(Display* display, Window root) {
    const Atom selection = XInternAtom(display, "WM_S0", False);
    if (XGetSelectionOwner(display, selection) == None) return false;

    const Atom supporting = XInternAtom(display, "_NET_SUPPORTING_WM_CHECK", False);
    Atom actual_type = None;
    int actual_format = 0;
    unsigned long item_count = 0;
    unsigned long bytes_after = 0;
    unsigned char* data = nullptr;
    const int status = XGetWindowProperty(
        display, root, supporting, 0, 1, False, XA_WINDOW,
        &actual_type, &actual_format, &item_count, &bytes_after, &data);
    if (status != Success || !data || actual_type != XA_WINDOW ||
        actual_format != 32 || item_count < 1) {
        if (data) XFree(data);
        return false;
    }
    const Window supporting_window =
        reinterpret_cast<const Window*>(data)[0];
    XFree(data);
    if (supporting_window == None) return false;

    data = nullptr;
    const int self_status = XGetWindowProperty(
        display, supporting_window, supporting, 0, 1, False, XA_WINDOW,
        &actual_type, &actual_format, &item_count, &bytes_after, &data);
    const bool self_consistent =
        self_status == Success && data && actual_type == XA_WINDOW &&
        actual_format == 32 && item_count >= 1 &&
        reinterpret_cast<const Window*>(data)[0] == supporting_window;
    if (data) XFree(data);
    return self_consistent;
}

std::optional<std::string> read_display_number(int fd) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    std::string number;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) break;
        pollfd descriptor{fd, POLLIN, 0};
        const int ready = ::poll(&descriptor, 1, static_cast<int>(remaining.count()));
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) break;

        char byte = 0;
        const auto count = ::read(fd, &byte, 1);
        if (count < 0 && errno == EINTR) continue;
        if (count != 1) break;
        if (byte == '\n' && !number.empty()) return number;
        if (byte < '0' || byte > '9' || number.size() == 6) break;
        number.push_back(byte);
    }
    return std::nullopt;
}

}  // namespace

SessionSupervisor::SessionSupervisor(SessionResources resources)
    : resources_(std::move(resources)) {
    resources_.display.clear();
}

SessionSupervisor::~SessionSupervisor() = default;

void SessionSupervisor::record_process(OwnedProcess process) {
    processes_.push_back(std::move(process));
}

std::optional<std::uint64_t> SessionSupervisor::process_start_time(pid_t pid) {
    pid_t pgid = -1;
    std::uint64_t ticks = 0;
    if (!read_proc_stat(pid, &pgid, &ticks, nullptr)) {
        return std::nullopt;
    }
    return ticks;
}

bool SessionSupervisor::still_owned(const OwnedProcess& process) const {
    if (process.pid <= 0 || process.pgid <= 0 || process.start_time_ticks == 0) {
        return false;
    }
    pid_t actual_pgid = -1;
    std::uint64_t actual_start = 0;
    if (!read_proc_stat(process.pid, &actual_pgid, &actual_start, nullptr)) {
        return false;
    }
    return actual_pgid == process.pgid && actual_start == process.start_time_ticks;
}

bool SessionSupervisor::request_process_signal(const OwnedProcess& process,
                                               int signal,
                                               std::string* error) const {
    if (!still_owned(process)) {
        if (error) *error = "owned process identity no longer matches";
        return false;
    }
    if (::kill(process.pid, signal) != 0) {
        if (error) *error = std::strerror(errno);
        return false;
    }
    return true;
}

bool SessionSupervisor::request_group_signal(const OwnedProcess& process,
                                             int signal,
                                             std::string* error) const {
    if (process.kind != ProcessKind::ApplicationGroup || !still_owned(process)) {
        if (error) *error = "owned application-group identity no longer matches";
        return false;
    }
    if (::kill(-process.pgid, signal) != 0) {
        if (error) *error = std::strerror(errno);
        return false;
    }
    return true;
}

OwnedProcess* SessionSupervisor::find_process(ProcessKind kind) {
    for (auto& process : processes_) {
        if (process.kind == kind) return &process;
    }
    return nullptr;
}

const OwnedProcess* SessionSupervisor::find_process(ProcessKind kind) const {
    for (const auto& process : processes_) {
        if (process.kind == kind) return &process;
    }
    return nullptr;
}

bool SessionSupervisor::record_child(pid_t pid, ProcessKind kind,
                                     const std::string& label,
                                     std::string* error) {
    // Parent-side setpgid closes the race with a quickly exec'ing child; the
    // child also calls setpgid before exec so the group is created early.
    if (::setpgid(pid, pid) != 0 && errno != EACCES && errno != ESRCH) {
        if (error) *error = "setpgid failed: " + std::string(std::strerror(errno));
        return false;
    }
    pid_t pgid = -1;
    std::uint64_t start = 0;
    if (!read_proc_stat(pid, &pgid, &start, error)) return false;
    record_process(OwnedProcess{pid, pgid, start, kind, label});
    return true;
}

bool SessionSupervisor::start_xvfb(unsigned width, unsigned height,
                                   unsigned depth, std::string* error) {
    if (runtime_) {
        if (error) *error = "session runtime has already been prepared";
        return false;
    }
    if (width == 0 || height == 0 || depth == 0) {
        if (error) *error = "invalid Xvfb dimensions";
        return false;
    }
    runtime_ = std::make_unique<SessionRuntime>();
    if (!runtime_->prepare(resources_, error)) return false;
    const int log_fd = runtime_->log_descriptor(resources_.xvfb_log);

    int display_pipe[2]{};
    if (::pipe2(display_pipe, O_CLOEXEC) != 0) {
        if (error) *error = "pipe failed: " + std::string(std::strerror(errno));
        return false;
    }
    if (display_pipe[1] <= STDERR_FILENO) {
        const int writer = ::fcntl(display_pipe[1], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        const int dup_error = errno;
        ::close(display_pipe[1]);
        if (writer < 0) {
            ::close(display_pipe[0]);
            if (error) *error = "duplicate display pipe writer: " + std::string(std::strerror(dup_error));
            return false;
        }
        display_pipe[1] = writer;
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(display_pipe[0]);
        ::close(display_pipe[1]);
        if (error) *error = "fork failed: " + std::string(std::strerror(errno));
        return false;
    }
    if (pid == 0) {
        ::setpgid(0, 0);
        ::umask(0077);
        ::setenv("XAUTHORITY", resources_.xauthority.c_str(), 1);
        ::close(display_pipe[0]);
        if (::fcntl(display_pipe[1], F_SETFD, 0) != 0) _exit(126);
        redirect_log_or_null(log_fd);
        const std::string fd = std::to_string(display_pipe[1]);
        const std::string screen = "0";
        const std::string geometry = std::to_string(width) + "x" +
                                     std::to_string(height) + "x" +
                                     std::to_string(depth);
        ::execlp("Xvfb", "Xvfb", "-displayfd", fd.c_str(), "-screen",
                 screen.c_str(), geometry.c_str(), "-auth",
                 resources_.xauthority.c_str(), "-nolisten", "tcp", "-noreset",
                 static_cast<char*>(nullptr));
        _exit(127);
    }
    ::close(display_pipe[1]);
    std::string record_error;
    if (!record_child(pid, ProcessKind::Xvfb, "Xvfb", &record_error)) {
        ::kill(pid, SIGTERM);
        ::waitpid(pid, nullptr, 0);
        ::close(display_pipe[0]);
        if (error) *error = record_error;
        return false;
    }

    const auto display_number = read_display_number(display_pipe[0]);
    ::close(display_pipe[0]);
    if (!display_number) {
        if (error) *error = "Xvfb did not return a valid display number";
        return false;
    }
    resources_.display = ":" + *display_number;
    return true;
}

bool SessionSupervisor::wait_for_x_ready(unsigned timeout_ms,
                                         std::string* error) {
    if (resources_.display.empty()) {
        if (error) *error = "no session display has been allocated";
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto* xvfb = find_process(ProcessKind::Xvfb);
        if (!xvfb || !still_owned(*xvfb)) {
            if (error) *error = "owned Xvfb exited before readiness";
            return false;
        }
        {
            ScopedEnvironment auth("XAUTHORITY", resources_.xauthority);
            Display* display = XOpenDisplay(resources_.display.c_str());
            if (display) {
                int hosts = 0;
                Bool enabled = False;
                XHostAddress* list = XListHosts(display, &hosts, &enabled);
                if (list) XFree(list);
                XCloseDisplay(display);
                if (!enabled || hosts != 0) {
                    if (error) *error = "Xvfb access controls permit a host-based bypass";
                    return false;
                }
                x_ready_ = true;
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    if (error) *error = "Xvfb readiness timeout";
    return false;
}

bool SessionSupervisor::start_openbox(std::string* error) {
    if (find_process(ProcessKind::WindowManager)) {
        if (error) *error = "Openbox is already recorded for this session";
        return false;
    }
    const auto* xvfb = find_process(ProcessKind::Xvfb);
    if (!x_ready_ || !xvfb || !still_owned(*xvfb)) {
        if (error) *error = "authenticated Xvfb must be ready before starting Openbox";
        return false;
    }
    const int log_fd = runtime_->log_descriptor(resources_.wm_log);

    const pid_t pid = ::fork();
    if (pid < 0) {
        if (error) *error = "fork failed: " + std::string(std::strerror(errno));
        return false;
    }
    if (pid == 0) {
        ::setpgid(0, 0);
        ::umask(0077);
        ::setenv("DISPLAY", resources_.display.c_str(), 1);
        ::setenv("XAUTHORITY", resources_.xauthority.c_str(), 1);
        const std::string xdg = resources_.runtime_directory + "/xdg-config";
        ::setenv("XDG_CONFIG_HOME", xdg.c_str(), 1);
        redirect_log_or_null(log_fd);
        ::execlp("openbox", "openbox", "--config-file",
                 resources_.wm_config.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    std::string record_error;
    if (!record_child(pid, ProcessKind::WindowManager, "openbox", &record_error)) {
        ::kill(pid, SIGTERM);
        ::waitpid(pid, nullptr, 0);
        if (error) *error = record_error;
        return false;
    }
    return true;
}

bool SessionSupervisor::launch_application(const std::vector<std::string>& argv,
                                           std::string* error) {
    if (argv.empty() || argv.front().empty()) {
        if (error) *error = "application argv is empty";
        return false;
    }
    if (find_process(ProcessKind::ApplicationGroup)) {
        if (error) *error = "application process group is already recorded";
        return false;
    }
    const auto* wm = find_process(ProcessKind::WindowManager);
    const auto* xvfb = find_process(ProcessKind::Xvfb);
    if (!wm_ready_ || !wm || !still_owned(*wm) || !xvfb || !still_owned(*xvfb)) {
        if (error) *error = "authenticated display and Openbox must be ready before app launch";
        return false;
    }
    const int log_fd = runtime_->log_descriptor(resources_.application_log);

    const pid_t pid = ::fork();
    if (pid < 0) {
        if (error) *error = "fork failed: " + std::string(std::strerror(errno));
        return false;
    }
    if (pid == 0) {
        ::setpgid(0, 0);
        ::umask(0077);
        ::setenv("DISPLAY", resources_.display.c_str(), 1);
        ::setenv("XAUTHORITY", resources_.xauthority.c_str(), 1);
        redirect_log_or_null(log_fd);

        std::vector<char*> child_argv;
        child_argv.reserve(argv.size() + 1);
        for (const auto& argument : argv) {
            child_argv.push_back(const_cast<char*>(argument.c_str()));
        }
        child_argv.push_back(nullptr);
        ::execvp(child_argv.front(), child_argv.data());
        _exit(127);
    }
    std::string record_error;
    if (!record_child(pid, ProcessKind::ApplicationGroup,
                      "application: " + argv.front(), &record_error)) {
        ::kill(pid, SIGTERM);
        ::waitpid(pid, nullptr, 0);
        if (error) *error = record_error;
        return false;
    }
    return true;
}

bool SessionSupervisor::wait_for_wm_ready(unsigned timeout_ms,
                                          std::string* error) {
    if (resources_.display.empty()) {
        if (error) *error = "no session display has been allocated";
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto* wm = find_process(ProcessKind::WindowManager);
        if (!wm || !still_owned(*wm)) {
            if (error) *error = "owned Openbox exited before WM readiness";
            return false;
        }
        ScopedEnvironment auth("XAUTHORITY", resources_.xauthority);
        Display* display = XOpenDisplay(resources_.display.c_str());
        if (display) {
            const bool ready = wm_properties_ready(display, DefaultRootWindow(display));
            XCloseDisplay(display);
            if (ready) {
                wm_ready_ = true;
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    if (error) *error = "Openbox WM readiness timeout";
    return false;
}

bool SessionSupervisor::wait_for_process(const OwnedProcess& process,
                                         bool process_group,
                                         unsigned timeout_ms) const {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        int status = 0;
        const pid_t waited = ::waitpid(process.pid, &status, WNOHANG);
        if (waited < 0 && errno != EINTR && errno != ECHILD) return false;
        if (waited == process.pid || (waited < 0 && errno == ECHILD)) {
            if (!process_group || !group_is_alive(process.pgid)) return true;
        }
        if (process_group ? !group_is_alive(process.pgid) : !pid_is_alive(process.pid)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    int status = 0;
    const pid_t waited = ::waitpid(process.pid, &status, WNOHANG);
    if (waited == process.pid || (waited < 0 && errno == ECHILD)) {
        if (!process_group || !group_is_alive(process.pgid)) return true;
    }
    return process_group ? !group_is_alive(process.pgid) : !pid_is_alive(process.pid);
}

StopReport SessionSupervisor::stop_ordered(unsigned term_grace_ms,
                                            unsigned kill_grace_ms) {
    StopReport report;
    auto stop_one = [this, &report, term_grace_ms, kill_grace_ms](ProcessKind kind,
                                                                  bool group,
                                                                  const char* name) {
        OwnedProcess* process = find_process(kind);
        if (!process) return;
        std::string error;
        const bool signaled = group
            ? request_group_signal(*process, SIGTERM, &error)
            : request_process_signal(*process, SIGTERM, &error);
        if (!signaled && still_owned(*process)) {
            report.complete = false;
            report.errors.push_back(std::string(name) + " SIGTERM: " + error);
            return;
        }
        if (wait_for_process(*process, group, term_grace_ms)) return;

        error.clear();
        const bool killed = group
            ? request_group_signal(*process, SIGKILL, &error)
            : request_process_signal(*process, SIGKILL, &error);
        if (!killed && still_owned(*process)) {
            report.complete = false;
            report.errors.push_back(std::string(name) + " SIGKILL: " + error);
            return;
        }
        if (!wait_for_process(*process, group, kill_grace_ms)) {
            report.complete = false;
            report.errors.push_back(std::string(name) + " remained alive after SIGKILL");
        }
    };

    stop_one(ProcessKind::ApplicationGroup, true, "application group");
    stop_one(ProcessKind::WindowManager, false, "Openbox");
    stop_one(ProcessKind::Xvfb, false, "Xvfb");
    return report;
}

bool SessionSupervisor::cleanup_owned_files(std::string* error) const {
    for (const auto& process : processes_) {
        if (still_owned(process) ||
            (process.kind == ProcessKind::ApplicationGroup && group_is_alive(process.pgid))) {
            if (error) *error = "cannot remove session files while an owned process may remain";
            return false;
        }
    }
    return !runtime_ || runtime_->cleanup(error);
}

}  // namespace xgshell::s01
