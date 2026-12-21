#include "xgshell/server/session_supervisor.hpp"
#include "xgshell/server/x11_observer.hpp"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

namespace {
namespace fs = std::filesystem;
using xgshell::common::SessionResources;
using xgshell::server::SessionSupervisor;

void check(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

class ScratchDirectory {
public:
    ScratchDirectory() {
        std::string pattern = (fs::current_path() / "m1-02-test-XXXXXX").string();
        check(::mkdtemp(pattern.data()) != nullptr, "cannot create private test directory");
        path = pattern;
    }

    ~ScratchDirectory() {
        std::error_code error;
        fs::remove_all(path, error);
    }

    fs::path path;
};

SessionResources resources_for(const fs::path& runtime, const fs::path& config) {
    SessionResources resources;
    resources.runtime_directory = runtime;
    resources.wm_config = config;
    resources.xauthority = runtime / "authority";
    resources.xvfb_log = runtime / "xvfb.log";
    resources.wm_log = runtime / "openbox.log";
    resources.application_log = runtime / "app.log";
    return resources;
}

class TestSession {
public:
    explicit TestSession(const SessionResources& resources) : supervisor(resources) {}

    ~TestSession() {
        if (!stopped_) {
            if (supervisor.stop_ordered(1000, 500).complete) supervisor.cleanup_owned_files();
        }
    }

    void stop_and_clean() {
        const auto stopped = supervisor.stop_ordered(2000, 500);
        check(stopped.complete, stopped.errors.empty() ? "owned process cleanup failed" : stopped.errors.front().message);
        for (const auto& child : supervisor.processes()) {
            check(::kill(child.pid, 0) == -1 && errno == ESRCH, "owned process remains");
        }
        std::string error;
        const bool cleaned = supervisor.cleanup_owned_files(&error);
        check(cleaned, "file cleanup: " + error);
        stopped_ = true;
    }

    SessionSupervisor supervisor;

private:
    bool stopped_ = false;
};

void check_mode(const fs::path& path, mode_t mode) {
    struct stat info{};
    check(::lstat(path.c_str(), &info) == 0 && (info.st_mode & 07777) == mode,
          "unexpected permissions on " + path.filename().string());
}

void verify_path_rejections(const fs::path& scratch, const fs::path& config) {
    const auto kept = scratch / "xgshell-kept";
    fs::create_directory(kept);
    check(::chmod(kept.c_str(), 0700) == 0, "chmod test fixture");
    std::ofstream(kept / "unrelated") << "keep this";
    const auto alias = scratch / "xgshell-alias";
    fs::create_directory_symlink(kept, alias);

    auto expect_rejection = [](const SessionResources& resources, const std::string& reason) {
        TestSession session(resources);
        std::string error;
        check(!session.supervisor.start_xvfb(320, 240, 24, &error), "unsafe path was accepted");
        check(error.find(reason) != std::string::npos, "unexpected rejection: " + error);
        check(session.supervisor.processes().empty(), "a child started for an unsafe path");
        session.stop_and_clean();
    };

    expect_rejection(resources_for(alias, config), "open private runtime directory");

    check(::chmod(kept.c_str(), 0755) == 0, "chmod test fixture");
    expect_rejection(resources_for(kept, config), "mode 0700");
    check(::chmod(kept.c_str(), 0700) == 0, "chmod test fixture");

    auto outside = resources_for(kept, config);
    outside.xvfb_log = (scratch / "outside.log").string();
    expect_rejection(outside, "must be direct children");

    fs::create_symlink(kept / "unrelated", kept / "xvfb.log");
    expect_rejection(resources_for(kept, config), "create private log");
    check(fs::is_symlink(kept / "xvfb.log") && !fs::exists(kept / "authority"),
          "partial startup must preserve the symlink and remove its own authority");

    std::ifstream contents(kept / "unrelated");
    std::string line;
    std::getline(contents, line);
    check(line == "keep this" && fs::is_symlink(alias), "cleanup changed unrelated files");

    const auto fresh = scratch / "xgshell-fresh";
    expect_rejection(resources_for(fresh, scratch / "missing.xml"), "Openbox config");
    check(!fs::exists(fresh), "failed preparation left its new runtime directory behind");
}

bool can_connect(const std::string& display, const std::string& authority) {
    check(::setenv("XAUTHORITY", authority.c_str(), 1) == 0, "set test Xauthority");
    Display* connection = XOpenDisplay(display.c_str());
    if (!connection) return false;
    XCloseDisplay(connection);
    return true;
}

void verify_observer(const std::string& display, const std::string& authority,
                     const std::string& wm_log) {
    using namespace xgshell::server;
    check(::setenv("XAUTHORITY", authority.c_str(), 1) == 0, "set observer authority");
    std::unique_ptr<Display, decltype(&XCloseDisplay)> client(XOpenDisplay(display.c_str()), XCloseDisplay);
    check(client != nullptr, "open test client display");
    Display* connection = client.get();
    const Window root = DefaultRootWindow(connection);
    std::vector<SemanticEvent> events;
    std::string error;
    auto observer = X11WindowObserver::open(display.c_str(),
        [&events](const SemanticEvent& event) { events.push_back(event); }, &error);
    check(observer != nullptr, "open observer: " + error);

    const Window window = XCreateSimpleWindow(connection, root, 10, 20, 120, 90, 0, 0, 0);
    auto until = [&](auto ready, const char* reason) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        do {
            const bool polled = observer->poll(&error);
            check(polled, error);
            if (ready()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now() < deadline);
        XWindowAttributes attrs{};
        if (XGetWindowAttributes(connection, window, &attrs)) {
            std::cerr << "Test client map state=" << attrs.map_state
                      << " override_redirect=" << attrs.override_redirect << '\n';
        }
        std::ifstream openbox(wm_log);
        if (openbox.peek() != std::char_traits<char>::eof()) std::cerr << openbox.rdbuf();
        for (const auto* name : {"_NET_CLIENT_LIST", "WM_STATE"}) {
            const Atom key = XInternAtom(connection, name, False);
            Atom type = None;
            int format = 0;
            unsigned long count = 0, after = 0;
            unsigned char* data = nullptr;
            XGetWindowProperty(connection, name[0] == '_' ? root : window, key, 0, 16, False,
                               AnyPropertyType, &type, &format, &count, &after, &data);
            std::cerr << name << " client=" << window << " type=" << type << " format=" << format
                      << " items=" << count;
            if (data && format == 32) {
                for (unsigned long i = 0; i < count; ++i) {
                    unsigned long item = 0;
                    std::memcpy(&item, data + i * sizeof(item), sizeof(item));
                    std::cerr << ' ' << item;
                }
            }
            std::cerr << '\n';
            if (data) XFree(data);
        }
        for (const auto& event : events) {
            std::cerr << to_string(event.kind) << " xid=" << event.record.observation.xid
                      << " state=" << to_string(event.record.state)
                      << " reason=" << event.reason << '\n';
        }
        throw std::runtime_error(reason);
    };

    Atom delete_window = XInternAtom(connection, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(connection, window, &delete_window, 1);
    XMapWindow(connection, window);
    XSync(connection, False);
    auto state = [&](WindowState expected) {
        const auto record = observer->registry().find(window);
        return record && record->state == expected && !observer->has_pending_updates();
    };
    until([&] { return state(WindowState::Normal); }, "mapped client was not discovered");
    const auto first = observer->registry().find(window).value();
    check(first.counted && first.observation.parent != root && first.observation.supports_delete,
          "managed reparented client or WM_DELETE_WINDOW missing");
    check(observer->registry().managed_count() == 1, "frame was counted as a second client");

    const auto next_request = NextRequest(observer->display());
    const bool idle = observer->poll(&error);
    check(idle, error);
    check(NextRequest(observer->display()) == next_request, "idle poll sent X11 queries");

    check(observer->request_resize(first.lifetime_id, 190, 130), "resize request rejected");
    until([&] {
        const auto record = observer->registry().find(window);
        return record && record->observation.geometry.width == 190 &&
               record->observation.geometry.height == 130 && !observer->has_pending_updates();
    }, "client geometry was not updated");
    int root_x = 0;
    int root_y = 0;
    Window ignored = None;
    check(XTranslateCoordinates(connection, window, root, 0, 0, &root_x, &root_y, &ignored),
          "read test client root position");
    const auto resized = observer->registry().find(window).value();
    check(resized.observation.geometry.x == root_x && resized.observation.geometry.y == root_y &&
          resized.geometry_epoch > first.geometry_epoch, "geometry was not reported in root coordinates");

    XSizeHints hints{};
    hints.flags = PMinSize | PMaxSize;
    hints.min_width = 160;
    hints.min_height = 120;
    hints.max_width = 240;
    hints.max_height = 180;
    XSetWMNormalHints(connection, window, &hints);
    XSync(connection, False);
    check(observer->request_resize(first.lifetime_id, 1, 1), "min-clamped resize request accepted");
    until([&] {
        const auto record = observer->registry().find(window);
        return record && record->observation.geometry.width == 160 &&
               record->observation.geometry.height == 120 && !observer->has_pending_updates();
    }, "resize did not respect WM_NORMAL_HINTS minimum size");
    check(observer->request_resize(first.lifetime_id, 500, 400), "max-clamped resize request accepted");
    until([&] {
        const auto record = observer->registry().find(window);
        return record && record->observation.geometry.width == 240 &&
               record->observation.geometry.height == 180 && !observer->has_pending_updates();
    }, "resize did not respect WM_NORMAL_HINTS maximum size");
    hints.flags = 0;
    XSetWMNormalHints(connection, window, &hints);
    XSync(connection, False);

    XIconifyWindow(connection, window, DefaultScreen(connection));
    XFlush(connection);
    until([&] { return state(WindowState::Iconic); }, "Openbox iconification was not observed");
    check(observer->registry().managed_count() == 1, "minimize dropped the managed count");
    XWithdrawWindow(connection, window, DefaultScreen(connection));
    XFlush(connection);
    until([&] { return state(WindowState::Withdrawn); }, "Openbox withdrawal was not observed");
    check(observer->registry().managed_count() == 0, "withdrawal did not clear the managed count");
    XMapRaised(connection, window);
    XFlush(connection);
    until([&] { return state(WindowState::Normal); }, "remap was not observed");
    check(observer->registry().find(window)->lifetime_id == first.lifetime_id,
          "remapping changed the client's lifetime ID");

    XSetWindowAttributes popup_attrs{};
    popup_attrs.override_redirect = True;
    const Window popup = XCreateWindow(connection, root, 5, 5, 35, 28, 0, CopyFromParent,
                                       InputOutput, CopyFromParent, CWOverrideRedirect, &popup_attrs);
    const Atom type_atom = XInternAtom(connection, "_NET_WM_WINDOW_TYPE", False);
    const Atom menu = XInternAtom(connection, "_NET_WM_WINDOW_TYPE_POPUP_MENU", False);
    XChangeProperty(connection, popup, type_atom, XA_ATOM, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(&menu), 1);
    XSetTransientForHint(connection, popup, window);
    XMapWindow(connection, popup);
    XFlush(connection);
    auto saw_popup = [&](SemanticEventKind kind) {
        return std::any_of(events.begin(), events.end(), [=](const SemanticEvent& event) {
            return event.kind == kind && event.record.observation.xid == popup;
        });
    };
    until([&] { return saw_popup(SemanticEventKind::PopupCreate); }, "mapped popup not published");
    const auto first_popup = observer->registry().find(popup).value();
    check(first_popup.observation.transient_for == window && !first_popup.counted &&
          observer->registry().managed_count() == 1, "popup counted or missing its owner");
    XUnmapWindow(connection, popup);
    XFlush(connection);
    until([&] { return saw_popup(SemanticEventKind::PopupDismiss); }, "unmapped popup not dismissed");
    check(observer->registry().find(popup)->lifetime_id == first_popup.lifetime_id,
          "popup unmap retired the live window");

    until([&] { return !observer->has_pending_updates(); }, "observer never settled");
    check(observer->request_close(first.lifetime_id), "graceful close request rejected");
    XSync(connection, False);
    XEvent close{};
    check(XCheckTypedWindowEvent(connection, window, ClientMessage, &close) &&
          close.xclient.data.l[0] == static_cast<long>(delete_window) &&
          observer->registry().managed_count() == 1, "close did not send WM_DELETE_WINDOW");
    XDestroyWindow(connection, popup);
    XDestroyWindow(connection, window);
    XSync(connection, False);
    until([&] { return !observer->registry().find_lifetime(first.lifetime_id) &&
                       !observer->registry().find(popup); }, "destroy events did not retire windows");
    check(!observer->request_close(first.lifetime_id), "retired ID still accepted a close request");

    // Feed an obsolete client-list XID to trigger a real X11 BadWindow reply.
    const Atom client_list = XInternAtom(connection, "_NET_CLIENT_LIST", False);
    const Window stale = XCreateSimpleWindow(connection, root, 0, 0, 1, 1, 0, 0, 0);
    XDestroyWindow(connection, stale);
    XChangeProperty(connection, root, client_list, XA_WINDOW, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(&stale), 1);
    XSync(connection, False);
    until([&] { return !observer->has_pending_updates(); }, "stale client list entry did not settle");
    check(!observer->registry().find(stale), "disappeared client acquired a lifetime");

    const unsigned char invalid[] = "invalid";
    XChangeProperty(connection, root, client_list, XA_STRING, 8, PropModeReplace,
                    invalid, sizeof(invalid) - 1);
    XSync(connection, False);
    check(!observer->poll(&error) && error == "invalid X11 client list",
          "malformed root inventory was not reported as fatal");
    XChangeProperty(connection, root, client_list, XA_WINDOW, 32, PropModeReplace, nullptr, 0);
    XSync(connection, False);
    std::cout << "Observer verified idle polling, geometry, lifecycle, popup visibility, Close and fault handling\n";
}

void verify_live_startup(const fs::path& scratch, const fs::path& config) {
    const auto first = resources_for(scratch / "xgshell-first", config);
    const auto second = resources_for(scratch / "xgshell-second", config);
    TestSession a(first), b(second);
    std::string error;
    auto require = [&error](bool succeeded) { check(succeeded, error); };
    check(!a.supervisor.start_openbox(&error), "Openbox started before authenticated Xvfb");
    require(a.supervisor.start_xvfb(320, 240, 24, &error));
    require(b.supervisor.start_xvfb(320, 240, 24, &error));
    const auto display = a.supervisor.resources().display;
    const auto other_display = b.supervisor.resources().display;
    check(display != other_display, "independent Xvfb sessions shared a display");
    require(a.supervisor.wait_for_x_ready(3000, &error));
    require(b.supervisor.wait_for_x_ready(3000, &error));
    check_mode(first.runtime_directory, 0700);
    check_mode(first.xauthority, 0600);
    check(can_connect(display, first.xauthority), "session cookie rejected");
    check(!can_connect(display, "/dev/null"), "missing cookie accepted");
    check(!can_connect(display, second.xauthority), "another session's cookie accepted");
    check(can_connect(other_display, second.xauthority), "second session cookie rejected");

    require(a.supervisor.start_openbox(&error));
    check(!a.supervisor.launch_application({"/bin/sleep", "1"}, &error),
          "application started before Openbox readiness");
    require(a.supervisor.wait_for_wm_ready(5000, &error));
    verify_observer(display, first.xauthority, first.wm_log);
    require(a.supervisor.launch_application({"/bin/sleep", "30"}, &error));
    check(!a.supervisor.cleanup_owned_files(&error), "removed files while children were live");

    a.stop_and_clean();
    check(can_connect(other_display, second.xauthority), "first cleanup stopped the second display");
    auto disconnected = xgshell::server::X11WindowObserver::open(other_display.c_str());
    check(disconnected != nullptr, "open observer for display-loss check");
    b.stop_and_clean();
    check(!disconnected->poll(&error) && error.find("connection lost") != std::string::npos,
          "X11 disconnect was not reported as fatal");
    disconnected.reset();
    check(!fs::exists(first.runtime_directory) && !fs::exists(second.runtime_directory),
          "owned runtime directory remains");
    for (const auto& name : {display, other_display}) {
        const auto number = name.substr(1);
        check(!fs::exists("/tmp/.X" + number + "-lock") &&
                  !fs::exists("/tmp/.X11-unix/X" + number),
              "Xvfb socket or lock remains after stop");
    }
    const auto rejected = resources_for(scratch / "xgshell-invalid-screen", config);
    TestSession failed(rejected);
    check(!failed.supervisor.start_xvfb(320, 240, 123, &error),
          "Xvfb reported readiness for an unsupported screen depth");
    failed.stop_and_clean();
    check(!fs::exists(rejected.runtime_directory), "Xvfb failure left private files behind");
    std::cout << "Private displays " << display << " and " << other_display
              << ": authentication, readiness and cleanup verified\n";
}

}  // namespace

int main(int argc, char** argv) {
    try {
        ScratchDirectory scratch;
        const auto config = scratch.path / "openbox.xml";
        std::ofstream(config) << "<openbox_config xmlns=\"http://openbox.org/3.4/rc\"/>\n";
        check(::chmod(config.c_str(), 0600) == 0, "set test Openbox config permissions");
        if (argc == 2 && std::string(argv[1]) == "--live") {
            check(::setenv("HOME", scratch.path.c_str(), 1) == 0, "set test HOME");
            check(::setenv("XDG_CACHE_HOME", scratch.path.c_str(), 1) == 0, "set test cache path");
            verify_live_startup(scratch.path, config);
        } else {
            check(argc == 1, "usage: xgshell-session-runtime-test [--live]");
            verify_path_rejections(scratch.path, config);
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
