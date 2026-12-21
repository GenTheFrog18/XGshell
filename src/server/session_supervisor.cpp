#include "xgshell/server/session_supervisor.hpp"
#include "server/session_runtime.hpp"
#include "common/child_process.hpp"

#include <X11/Xatom.h>
#include <X11/Xlib.h>

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <cstring>
#include <mutex>
#include <poll.h>
#include <string>
#include <utility>
#include <unistd.h>

#include <chrono>
#include <thread>

namespace xgshell::server {
namespace {

using common::ApplicationExit;
using common::OwnedProcess;
using common::ProcessKind;
using common::SessionResources;
using common::StopReport;
using common::application_group_empty;
using common::child_exit;
using common::child_outcome;
using common::enable_child_reaping;
using common::spawn_child;
using common::stop_child;

class ScopedEnvironment {
public:
    ScopedEnvironment(const char* name, const std::string& value)
        : lock_(env_mutex()), name_(name) {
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
    static std::mutex& env_mutex() {
        static std::mutex m;
        return m;
    }
    std::lock_guard<std::mutex> lock_;
    std::string name_;
    std::string old_value_;
    bool had_old_ = false;
};

struct IgnoreX11Errors {
    XErrorHandler previous = XSetErrorHandler([](Display*, XErrorEvent*) { return 0; });
    ~IgnoreX11Errors() { XSetErrorHandler(previous); }
};

bool wm_properties_ready(Display* display, Window root) {
    // Wait for SubstructureRedirectMask so the app's first window map reaches Openbox.
    XWindowAttributes root_attributes{};
    if (!XGetWindowAttributes(display, root, &root_attributes) ||
        !(root_attributes.all_event_masks & SubstructureRedirectMask)) return false;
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
    Window supporting_window = None;
    std::memcpy(&supporting_window, data, sizeof(supporting_window));
    XFree(data);
    if (supporting_window == None) return false;

    data = nullptr;
    const int self_status = XGetWindowProperty(
        display, supporting_window, supporting, 0, 1, False, XA_WINDOW,
        &actual_type, &actual_format, &item_count, &bytes_after, &data);
    Window self_window = None;
    if (data && item_count >= 1) std::memcpy(&self_window, data, sizeof(self_window));
    const bool self_consistent =
        self_status == Success && data && actual_type == XA_WINDOW &&
        actual_format == 32 && item_count >= 1 &&
        self_window == supporting_window;
    if (data) XFree(data);
    return self_consistent;
}

void request_wm_round_trip(Display* display, Window root, Window probe) {
    XEvent event{};
    event.xclient.type = ClientMessage;
    event.xclient.window = probe;
    event.xclient.message_type = XInternAtom(display, "_NET_REQUEST_FRAME_EXTENTS", False);
    event.xclient.format = 32;
    XSendEvent(display, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &event);
    XFlush(display);
}

bool wm_round_trip_ready(Display* display, Window probe) {
    const Atom extents = XInternAtom(display, "_NET_FRAME_EXTENTS", False);
    Atom type = None;
    int format = 0;
    unsigned long count = 0, remainder = 0;
    unsigned char* data = nullptr;
    const int status = XGetWindowProperty(display, probe, extents, 0, 4, False, XA_CARDINAL,
                                          &type, &format, &count, &remainder, &data);
    if (data) XFree(data);
    return status == Success && type == XA_CARDINAL && format == 32 &&
           count == 4 && remainder == 0;
}

std::optional<std::string> read_display_number(int fd, const std::function<bool()>& canceled) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    std::string number;
    while (canceled ? !canceled() : std::chrono::steady_clock::now() < deadline) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (!canceled && remaining.count() <= 0) break;
        pollfd descriptor{fd, POLLIN, 0};
        const int ready = ::poll(&descriptor, 1, canceled ? 20 : static_cast<int>(remaining.count()));
        if (ready < 0 && errno == EINTR) continue;
        if (ready == 0 && canceled) continue;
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

bool authenticated_display(Display* display) {
    int hosts = 0;
    Bool enabled = False;
    XHostAddress* list = XListHosts(display, &hosts, &enabled);
    if (list) XFree(list);
    return enabled && hosts == 0;
}

}  // namespace

int run_readiness_probe(const char* mode) {
    if (std::strcmp(mode, "x") != 0 && std::strcmp(mode, "wm") != 0) return 2;
    const bool wm = std::strcmp(mode, "wm") == 0;
    IgnoreX11Errors ignore_errors;
    std::unique_ptr<Display, decltype(&XCloseDisplay)> display(nullptr, XCloseDisplay);
    Window probe = None;
    for (;;) {
        if (!display) display.reset(XOpenDisplay(nullptr));
        if (display) {
            if (!wm) return authenticated_display(display.get()) ? 0 : 1;
            const Window root = DefaultRootWindow(display.get());
            if (probe == None && wm_properties_ready(display.get(), root)) {
                probe = XCreateSimpleWindow(display.get(), root, 0, 0, 1, 1, 0, 0, 0);
            }
            if (probe != None) {
                if (wm_round_trip_ready(display.get(), probe)) return 0;
                request_wm_round_trip(display.get(), root, probe);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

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

bool SessionSupervisor::application_outcome(std::optional<ApplicationExit>& status, std::string* error) const {
    const auto* app = find_process(ProcessKind::ApplicationGroup);
    if (!app || !child_outcome(*app, status, error)) return false;
    if (!status) return true;
    // A launcher may have handed off to a child that has yet to map a window.
    const auto empty = application_group_empty(*app);
    if (!empty) return false;
    if (!*empty) status.reset();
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

bool SessionSupervisor::start_xvfb(unsigned width, unsigned height,
                                   unsigned depth, std::string* error) {
    return start_xvfb(width, height, depth, error, {});
}

bool SessionSupervisor::start_xvfb(unsigned width, unsigned height, unsigned depth,
                                   std::string* error, const std::function<bool()>& canceled) {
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
        child, {"Xvfb", "-displayfd", "3", "-screen", "0", geometry, "+extension", "GLX",
                "+extension", "RENDER", "+extension", "RANDR",
                "-auth", resources_.xauthority, "-nolisten", "tcp", "-noreset"},
        {{"XAUTHORITY", resources_.xauthority}}, log_fd, display_pipe[1], error);
    ::close(display_pipe[1]);
    if (!launched) {
        ::close(display_pipe[0]);
        return false;
    }
    processes_.push_back(std::move(child));

    const auto display_number = read_display_number(display_pipe[0], canceled);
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
                const bool authenticated = authenticated_display(display);
                XCloseDisplay(display);
                if (!authenticated) {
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

bool SessionSupervisor::check_readiness(bool wm, const std::function<bool()>& canceled) {
    const auto* required = find_process(wm ? ProcessKind::WindowManager : ProcessKind::Xvfb);
    const auto* xvfb = find_process(ProcessKind::Xvfb);
    if (!required || !xvfb || resources_.display.empty() || readiness_probe_) return false;

    // Probe in a child process so a hung X11 round-trip can always be canceled cleanly.
    auto& probe = readiness_probe_.emplace(OwnedProcess{-1, -1, 0, ProcessKind::Xvfb, "display readiness probe"});
    if (!spawn_child(probe, {"/proc/self/exe", "--readiness-probe-v1", wm ? "wm" : "x"},
                     {{"DISPLAY", resources_.display}, {"XAUTHORITY", resources_.xauthority}},
                     -1, -1, nullptr)) {
        readiness_probe_.reset();
        return false;
    }
    std::optional<int> status;
    while (!canceled() && still_owned(*required) && still_owned(*xvfb)) {
        if (!child_exit(probe, status, nullptr) || status) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const bool ready = status == 0 && !canceled() && still_owned(*required) && still_owned(*xvfb);
    if (stop_child(probe, 100, 500)) return false;
    readiness_probe_.reset();
    if (wm) wm_ready_ = ready;
    else x_ready_ = ready;
    return ready;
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
                      {"XCURSOR_SIZE", "24"},
                      {"XDG_CONFIG_HOME", resources_.runtime_directory + "/xdg-config"}},
                     log_fd, -1, error)) return false;
    processes_.push_back(std::move(child));
    return true;
}

bool SessionSupervisor::launch_application(const std::vector<std::string>& argv,
                                           std::string* error,
                                           const std::vector<std::pair<std::string, std::string>>& extra_env) {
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

    // Keep remote apps inside private Xvfb instead of probing Wayland, DRI3, or host DRM monitors.
    std::vector<std::pair<std::string, std::string>> env{
        {"DISPLAY", resources_.display},
        {"XAUTHORITY", resources_.xauthority},
        {"XCURSOR_SIZE", "24"},
        {"WAYLAND_DISPLAY", ""},
        {"WAYLAND_SOCKET", ""},
        {"XDG_SESSION_TYPE", "x11"},
        {"SDL_VIDEODRIVER", "x11"},
        {"SDL_RENDER_DRIVER", "software"},
        {"GDK_BACKEND", "x11"},
        {"QT_QPA_PLATFORM", "xcb"},
        {"MOZ_ENABLE_WAYLAND", "0"},
        {"MOZ_X11_EGL", "0"},
        {"EGL_PLATFORM", "x11"},
        {"LIBGL_DRI3_DISABLE", "1"},
    };
    env.insert(env.end(), extra_env.begin(), extra_env.end());
    OwnedProcess child{-1, -1, 0, ProcessKind::ApplicationGroup, "application"};
    if (!spawn_child(child, argv, env, log_fd, -1, error)) return false;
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
    IgnoreX11Errors ignore_errors;
    std::unique_ptr<Display, decltype(&XCloseDisplay)> display(nullptr, XCloseDisplay);
    Window probe = None;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto* wm = find_process(ProcessKind::WindowManager);
        if (!wm || !still_owned(*wm)) {
            if (error) *error = "owned Openbox exited before WM readiness";
            return false;
        }
        if (!display) {
            ScopedEnvironment auth("XAUTHORITY", resources_.xauthority);
            display.reset(XOpenDisplay(resources_.display.c_str()));
        }
        if (display) {
            const Window root = DefaultRootWindow(display.get());
            if (probe == None && wm_properties_ready(display.get(), root)) {
                // An unmapped probe is freed when this connection closes.
                probe = XCreateSimpleWindow(display.get(), root, 0, 0, 1, 1, 0, 0, 0);
            }
            if (probe != None && wm_round_trip_ready(display.get(), probe) && still_owned(*wm)) {
                wm_ready_ = true;
                return true;
            }
            // Retry until Openbox answers frame-extents, since its event loop starts slightly later.
            if (probe != None) request_wm_round_trip(display.get(), root, probe);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    if (error) *error = "Openbox WM readiness timeout";
    return false;
}

StopReport SessionSupervisor::stop_ordered(unsigned term_grace_ms,
                                            unsigned kill_grace_ms) {
    StopReport report;
    if (readiness_probe_) {
        if (auto issue = stop_child(*readiness_probe_, 100, 300)) {
            report.complete = false;
            report.errors.push_back(std::move(*issue));
        } else {
            readiness_probe_.reset();
        }
    }
    const unsigned infra_term = std::min(term_grace_ms, 400U);
    for (const auto kind : {ProcessKind::ApplicationGroup, ProcessKind::WindowManager, ProcessKind::Xvfb}) {
        auto* process = find_process(kind);
        if (!process) continue;
        const unsigned grace = kind == ProcessKind::ApplicationGroup ? term_grace_ms : infra_term;
        if (auto issue = stop_child(*process, grace, kill_grace_ms)) {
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

}  // namespace xgshell::server
