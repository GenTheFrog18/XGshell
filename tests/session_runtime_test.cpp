#include "xgshell/s01/session_supervisor.hpp"

#include <X11/Xlib.h>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
using xgshell::s01::SessionResources;
using xgshell::s01::SessionSupervisor;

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
    require(a.supervisor.launch_application({"/bin/sleep", "30"}, &error));
    check(!a.supervisor.cleanup_owned_files(&error), "removed files while children were live");

    a.stop_and_clean();
    check(can_connect(other_display, second.xauthority), "first cleanup stopped the second display");
    b.stop_and_clean();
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
