#include "xgshell/s01/session_supervisor.hpp"
#include "session_runtime.hpp"
#include "child_process.hpp"

#include <X11/Xatom.h>
#include <X11/Xlib.h>

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <cstring>
#include <poll.h>
#include <string>
#include <utility>
#include <unistd.h>

#include <chrono>
#include <thread>

namespace xgshell::s01 {
namespace {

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
    processes_.reserve(3);
}

SessionSupervisor::~SessionSupervisor() = default;

bool SessionSupervisor::still_owned(const OwnedProcess& process) const {
    const auto* owned = find_process(process.kind);
    std::optional<int> status;
    return owned && owned->pid == process.pid && child_exit(*owned, status, nullptr) && !status;
}

bool SessionSupervisor::application_exit(std::optional<int>& status, std::string* error) const {
    const auto* app = find_process(ProcessKind::ApplicationGroup);
    if (!app) {
        if (error) *error = "no application child";
        return false;
    }
    return child_exit(*app, status, error);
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
    if (!enable_child_reaping(error)) return false;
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

    const std::string geometry = std::to_string(width) + "x" +
                                 std::to_string(height) + "x" + std::to_string(depth);
    OwnedProcess child{-1, -1, 0, ProcessKind::Xvfb, "Xvfb"};
    const bool launched = spawn_child(
        child, {"Xvfb", "-displayfd", "3", "-screen", "0", geometry, "-auth",
                resources_.xauthority, "-nolisten", "tcp", "-noreset"},
        {{"XAUTHORITY", resources_.xauthority}}, log_fd, display_pipe[1], error);
    ::close(display_pipe[1]);
    if (!launched) {
        ::close(display_pipe[0]);
        return false;
    }
    processes_.push_back(std::move(child));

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

    OwnedProcess child{-1, -1, 0, ProcessKind::WindowManager, "Openbox"};
    if (!spawn_child(child, {"openbox", "--config-file", resources_.wm_config},
                     {{"DISPLAY", resources_.display}, {"XAUTHORITY", resources_.xauthority},
                      {"XDG_CONFIG_HOME", resources_.runtime_directory + "/xdg-config"}},
                     log_fd, -1, error)) return false;
    processes_.push_back(std::move(child));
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

    OwnedProcess child{-1, -1, 0, ProcessKind::ApplicationGroup, "application"};
    if (!spawn_child(child, argv,
                     {{"DISPLAY", resources_.display}, {"XAUTHORITY", resources_.xauthority}},
                     log_fd, -1, error)) return false;
    processes_.push_back(std::move(child));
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

StopReport SessionSupervisor::stop_ordered(unsigned term_grace_ms,
                                            unsigned kill_grace_ms) {
    StopReport report;
    for (const auto kind : {ProcessKind::ApplicationGroup, ProcessKind::WindowManager, ProcessKind::Xvfb}) {
        auto* process = find_process(kind);
        if (!process) continue;
        if (auto issue = stop_child(*process, term_grace_ms, kill_grace_ms)) {
            report.complete = false;
            report.errors.push_back(std::move(*issue));
        }
    }
    return report;
}

bool SessionSupervisor::cleanup_owned_files(std::string* error) const {
    for (const auto& process : processes_) {
        if (!process.cleanup_complete) {
            if (error) *error = "cannot remove session files until child cleanup is verified";
            return false;
        }
    }
    return !runtime_ || runtime_->cleanup(error);
}

}  // namespace xgshell::s01
