#include "xgshell/s01/session_supervisor.hpp"

#include <X11/Xatom.h>
#include <X11/Xlib.h>

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/random.h>
#include <sys/wait.h>
#include <utility>
#include <unistd.h>

#include <algorithm>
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

bool path_is_owned_directory(const std::filesystem::path& path) {
    const std::string name = path.filename().string();
    if (!path.is_absolute() || name.rfind("xgshell-", 0) != 0) return false;
    struct stat status{};
    if (::lstat(path.c_str(), &status) != 0 || !S_ISDIR(status.st_mode)) return false;
    return status.st_uid == ::geteuid();
}

bool path_is_below(const std::filesystem::path& parent,
                   const std::filesystem::path& child) {
    std::error_code error;
    const auto parent_abs = std::filesystem::absolute(parent, error).lexically_normal();
    if (error) return false;
    const auto child_abs = std::filesystem::absolute(child, error).lexically_normal();
    if (error) return false;
    auto parent_it = parent_abs.begin();
    auto child_it = child_abs.begin();
    for (; parent_it != parent_abs.end(); ++parent_it, ++child_it) {
        if (child_it == child_abs.end() || *parent_it != *child_it) return false;
    }
    return child_it != child_abs.end();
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

void redirect_log_or_null(const std::string& path) {
    const char* target = path.empty() ? "/dev/null" : path.c_str();
    const int fd = ::open(target, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) _exit(126);
    if (::dup2(fd, STDOUT_FILENO) < 0 || ::dup2(fd, STDERR_FILENO) < 0) _exit(126);
    if (fd > STDERR_FILENO) ::close(fd);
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

std::optional<std::string> make_cookie_hex() {
    std::array<unsigned char, 16> bytes{};
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const ssize_t count = ::getrandom(bytes.data() + offset,
                                          bytes.size() - offset, 0);
        if (count <= 0) return std::nullopt;
        offset += static_cast<std::size_t>(count);
    }
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (unsigned char byte : bytes) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 0x0f]);
    }
    return result;
}

bool install_xauthority(const std::string& path, const std::string& display,
                        std::string* error) {
    const auto cookie = make_cookie_hex();
    if (!cookie) {
        if (error) *error = "cannot obtain random Xauthority cookie";
        return false;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        if (error) *error = "fork for xauth failed: " + std::string(std::strerror(errno));
        return false;
    }
    if (pid == 0) {
        ::umask(0077);
        const std::string auth = "MIT-MAGIC-COOKIE-1";
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>("xauth"));
        argv.push_back(const_cast<char*>("-f"));
        argv.push_back(const_cast<char*>(path.c_str()));
        argv.push_back(const_cast<char*>("add"));
        argv.push_back(const_cast<char*>(display.c_str()));
        argv.push_back(const_cast<char*>(auth.c_str()));
        argv.push_back(const_cast<char*>(cookie->c_str()));
        argv.push_back(nullptr);
        ::execvp(argv.front(), argv.data());
        _exit(127);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (error) *error = "xauth failed to install the session display entry";
        return false;
    }
    return true;
}

}  // namespace

SessionSupervisor::SessionSupervisor(SessionResources resources)
    : resources_(std::move(resources)) {}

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
    if (find_process(ProcessKind::Xvfb)) {
        if (error) *error = "Xvfb is already recorded for this session";
        return false;
    }
    if (resources_.xauthority.empty() || resources_.xauthority == "/" ||
        ::access(resources_.xauthority.c_str(), R_OK) != 0) {
        if (error) *error = "session Xauthority file is not readable";
        return false;
    }
    if (width == 0 || height == 0 || depth == 0) {
        if (error) *error = "invalid Xvfb dimensions";
        return false;
    }

    int display_pipe[2]{};
    if (::pipe(display_pipe) != 0) {
        if (error) *error = "pipe failed: " + std::string(std::strerror(errno));
        return false;
    }
    const int flags = ::fcntl(display_pipe[1], F_GETFD);
    ::fcntl(display_pipe[1], F_SETFD, flags & ~FD_CLOEXEC);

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
        redirect_log_or_null(resources_.xvfb_log);
        const std::string fd = std::to_string(display_pipe[1]);
        const std::string screen = "0";
        const std::string geometry = std::to_string(width) + "x" +
                                     std::to_string(height) + "x" +
                                     std::to_string(depth);
        ::execlp("Xvfb", "Xvfb", "-displayfd", fd.c_str(), "-screen",
                 screen.c_str(), geometry.c_str(), "-auth",
                 resources_.xauthority.c_str(), "-nolisten", "tcp",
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

    pollfd descriptor{display_pipe[0], POLLIN | POLLHUP, 0};
    const int ready = ::poll(&descriptor, 1, 15000);
    char buffer[64]{};
    const ssize_t count = ready > 0 ? ::read(display_pipe[0], buffer, sizeof(buffer) - 1) : -1;
    ::close(display_pipe[0]);
    if (ready <= 0 || count <= 0) {
        stop_ordered(1000, 500);
        if (error) *error = "Xvfb did not return a display number";
        return false;
    }
    buffer[count] = '\0';
    std::string display_number(buffer);
    display_number.erase(std::remove_if(display_number.begin(), display_number.end(),
                                        [](unsigned char value) { return value == '\n' || value == '\r'; }),
                         display_number.end());
    if (display_number.empty() ||
        !std::all_of(display_number.begin(), display_number.end(),
                     [](unsigned char value) { return value >= '0' && value <= '9'; })) {
        stop_ordered(1000, 500);
        if (error) *error = "Xvfb returned an invalid display number";
        return false;
    }
    resources_.display = ":" + display_number;
    std::string auth_error;
    if (!install_xauthority(resources_.xauthority, resources_.display, &auth_error)) {
        stop_ordered(1000, 500);
        if (error) *error = auth_error;
        return false;
    }
    return true;
}

bool SessionSupervisor::wait_for_x_ready(unsigned timeout_ms,
                                         std::string* error) const {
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
        ScopedEnvironment auth("XAUTHORITY", resources_.xauthority);
        Display* display = XOpenDisplay(resources_.display.c_str());
        if (display) {
            XCloseDisplay(display);
            return true;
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
    if (resources_.display.empty() || resources_.xauthority.empty() ||
        resources_.wm_config.empty() ||
        ::access(resources_.xauthority.c_str(), R_OK) != 0 ||
        ::access(resources_.wm_config.c_str(), R_OK) != 0) {
        if (error) *error = "session display, Xauthority, or WM config is unavailable";
        return false;
    }
    if (!resources_.runtime_directory.empty()) {
        std::error_code fs_error;
        std::filesystem::create_directories(
            std::filesystem::path(resources_.runtime_directory) / "xdg-config", fs_error);
        if (fs_error) {
            if (error) *error = "cannot create session XDG directory: " + fs_error.message();
            return false;
        }
    }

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
        if (!resources_.runtime_directory.empty()) {
            const std::string xdg =
                (std::filesystem::path(resources_.runtime_directory) / "xdg-config").string();
            ::setenv("XDG_CONFIG_HOME", xdg.c_str(), 1);
        }
        redirect_log_or_null(resources_.wm_log);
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
    if (resources_.display.empty() || resources_.xauthority.empty()) {
        if (error) *error = "session display or Xauthority is unavailable";
        return false;
    }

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
        redirect_log_or_null(resources_.application_log);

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
                                          std::string* error) const {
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
            if (ready) return true;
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
    if (resources_.runtime_directory.empty()) {
        if (error) *error = "no session runtime directory recorded";
        return false;
    }
    for (const auto& process : processes_) {
        if (still_owned(process)) {
            if (error) *error = "cannot remove session files while an owned process remains";
            return false;
        }
    }
    const std::filesystem::path runtime(resources_.runtime_directory);
    if (!path_is_owned_directory(runtime)) {
        if (error) *error = "runtime directory is not an owner-verified xgshell-* directory";
        return false;
    }
    const std::vector<std::string> files = {
        resources_.xauthority, resources_.wm_config,
        resources_.xvfb_log, resources_.wm_log, resources_.application_log,
    };
    for (const std::string& value : files) {
        if (value.empty()) continue;
        const std::filesystem::path path(value);
        if (!path_is_below(runtime, path)) {
            if (error) *error = "session file is outside the recorded runtime directory";
            return false;
        }
        struct stat status{};
        if (::lstat(path.c_str(), &status) == 0 && S_ISLNK(status.st_mode)) {
            if (error) *error = "refusing to remove a symlinked session file";
            return false;
        }
    }
    std::error_code fs_error;
    std::filesystem::remove_all(runtime, fs_error);
    if (fs_error) {
        if (error) *error = "runtime cleanup failed: " + fs_error.message();
        return false;
    }
    return true;
}

}  // namespace xgshell::s01
