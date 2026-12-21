#include "common/child_process.hpp"
#include "common/terminal_ui.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {

using namespace xgshell::common;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

struct Scratch {
    Scratch() {
        auto pattern = (fs::current_path() / "child-process-test-XXXXXX").string();
        require(::mkdtemp(pattern.data()) != nullptr, "make scratch directory");
        path = pattern;
    }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    fs::path path;
};

struct TestChild {
    OwnedProcess child{-1, -1, 0, ProcessKind::ApplicationGroup, "test child"};
    ~TestChild() {
        if (child.pid > 0 && !child.cleanup_complete) stop_child(child, 100, 1000);
    }
    void launch(const std::vector<std::string>& args, int log = -1) {
        std::string error;
        const bool started = spawn_child(child, args, {}, log, -1, &error);
        require(started, error);
    }
    void stop() {
        const auto issue = stop_child(child, 120, 1000);
        if (issue) throw std::runtime_error(issue->message);
    }
};

int probe(const std::string& mode, int inherited_fd) {
    if (mode == "--io") {
        char input = 0;
        if (::fcntl(inherited_fd, F_GETFD) >= 0 || errno != EBADF) return 40;
        if (::read(STDIN_FILENO, &input, 1) != 0) return 41;
        std::cout << "stdout marker\n";
        std::cerr << "stderr marker\n";
        return 7;
    }
    if (mode == "--orphan") {
        int ready[2];
        if (::pipe(ready) != 0) return 42;
        const pid_t descendant = ::fork();
        if (descendant < 0) return 43;
        if (descendant == 0) {
            ::close(ready[0]);
            if (::signal(SIGTERM, SIG_IGN) == SIG_ERR || ::write(ready[1], "r", 1) != 1) _exit(44);
            ::close(ready[1]);
            // Also give the fixture a finite lifetime if cleanup regresses.
            ::sleep(8);
            _exit(0);
        }
        ::close(ready[1]);
        char byte = 0;
        if (::read(ready[0], &byte, 1) != 1) return 45;
        ::close(ready[0]);
        std::cout << descendant << '\n';
        return 17;
    }
    if (mode == "--fd3") {
        return ::write(3, "ok\n", 3) == 3 ? 0 : 47;
    }
    return 46;
}

int wait_for_status(const OwnedProcess& child) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
        std::string error;
        std::optional<int> status;
        const bool observed = child_exit(child, status, &error);
        require(observed, error);
        if (status) return *status;
        std::this_thread::sleep_for(5ms);
    }
    throw std::runtime_error("child did not exit in time");
}

std::string read_log(const fs::path& path) {
    std::ifstream input(path);
    std::ostringstream out;
    out << input.rdbuf();
    return out.str();
}

void verify(const std::string& program, const fs::path& scratch) {
    std::string error;
    const bool reaper = enable_child_reaping(&error);
    require(reaper, error);

    OwnedProcess missing;
    require(!spawn_child(missing, {(scratch / "missing").string()}, {}, -1, -1, &error) &&
            missing.pid < 0 && error.find("launch") != std::string::npos, "missing executable status");

    const auto invalid = scratch / "no-interpreter";
    std::ofstream(invalid) << "exit 0\n";
    require(::chmod(invalid.c_str(), 0700) == 0, "set executable mode");
    require(!spawn_child(missing, {invalid.string()}, {}, -1, -1, &error),
            "an invalid executable must not trigger a shell fallback");

    const int fd = ::open((scratch / "inherited").c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
    require(fd >= 0, "open test descriptor");
    const int leaked_fd = ::fcntl(fd, F_DUPFD, 150);
    ::close(fd);
    require(leaked_fd >= 150, "duplicate test descriptor without close-on-exec");
    const auto log = scratch / "redirected.log";
    const int log_fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    require(log_fd >= 0, "open explicit test log");
    TestChild io;
    io.launch({program, "--io", std::to_string(leaked_fd)}, log_fd);
    ::close(log_fd);
    ::close(leaked_fd);
    require(wait_for_status(io.child) == 7, "child IO or descriptor check failed");
    io.stop();
    const auto markers = read_log(log);
    require(markers.find("stdout marker") != std::string::npos &&
            markers.find("stderr marker") != std::string::npos, "explicit log did not receive output");
    TestChild silent;
    silent.launch({program, "--io", "150"});
    require(wait_for_status(silent.child) == 7, "default output child did not exit normally");
    silent.stop();

    const auto orphan_log = scratch / "orphan.log";
    const int orphan_fd = ::open(orphan_log.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    require(orphan_fd >= 0, "open group test log");
    TestChild app, unrelated;
    unrelated.child.kind = ProcessKind::WindowManager;
    unrelated.launch({"/bin/sleep", "8"});
    app.launch({program, "--orphan"}, orphan_fd);
    ::close(orphan_fd);
    require(wait_for_status(app.child) == 17, "application leader status was lost");
    const auto descendant = static_cast<pid_t>(std::stoi(read_log(orphan_log)));
    require(::getpgid(descendant) == app.child.pgid, "descendant did not remain in the application group");
    const auto started = std::chrono::steady_clock::now();
    app.stop();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    require(elapsed >= 120ms && elapsed < 2s, "TERM grace or KILL escalation failed");
    require(!fs::exists("/proc/" + std::to_string(descendant)), "orphan was not reaped");
    std::optional<int> unrelated_status;
    require(child_exit(unrelated.child, unrelated_status, nullptr) && !unrelated_status,
            "unrelated process was affected by group cleanup");
    unrelated.stop();

    // A CLOEXEC descriptor sitting at fd 3 must stay open in the child.
    int fd3_pipe[2]{};
    require(::pipe2(fd3_pipe, O_CLOEXEC) == 0, "create fd3 regression pipe");
    int saved_fd3 = -1;
    if (fd3_pipe[1] != 3) {
        saved_fd3 = ::fcntl(3, F_DUPFD_CLOEXEC, 10);
        require(::dup3(fd3_pipe[1], 3, O_CLOEXEC) == 3, "pin CLOEXEC pipe writer to fd 3");
        ::close(fd3_pipe[1]);
        fd3_pipe[1] = 3;
    }
    {
        TestChild fd3_child;
        std::string fd3_error;
        require(spawn_child(fd3_child.child, {program, "--fd3"}, {}, -1, 3, &fd3_error), fd3_error);
        ::close(fd3_pipe[1]);
        if (saved_fd3 >= 0) {
            ::dup3(saved_fd3, 3, O_CLOEXEC);
            ::close(saved_fd3);
        }
        char buf[8]{};
        const auto got = ::read(fd3_pipe[0], buf, sizeof(buf));
        ::close(fd3_pipe[0]);
        require(got == 3 && std::string_view(buf, 3) == "ok\n", "child did not inherit CLOEXEC fd 3");
        require(wait_for_status(fd3_child.child) == 0, "fd3 child exit status");
        fd3_child.stop();
    }

    TestChild lost;
    lost.launch({"/bin/true"});
    require(wait_for_status(lost.child) == 0, "observe child before simulating external reap");
    require(::waitpid(lost.child.pid, nullptr, 0) == lost.child.pid, "simulate external reaper");
    const auto issue = stop_child(lost.child, 10, 10);
    require(issue && issue->reason == StopFailure::OwnershipLost, "lost ownership must fail closed");
    lost.child.cleanup_complete = true;

    // Verify fast pidfd reaping and clean terminal UI helpers.
    OwnedProcess fast;
    fast.kind = ProcessKind::LocalWorker;
    fast.label = "fast-reap";
    std::string fast_err;
    const auto t0 = std::chrono::steady_clock::now();
    require(spawn_child(fast, {"/bin/true"}, {}, -1, -1, &fast_err), fast_err);
    std::optional<int> fast_status;
    require(reap_child(fast, 1000, &fast_status) && fast_status && WIFEXITED(*fast_status) && WEXITSTATUS(*fast_status) == 0,
            "pidfd reap_child must reap cleanly with exit 0");
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    require(elapsed_ms < 500, "pidfd reap took unexpectedly long");

    set_color_disabled(true);
    require(!color_enabled(STDOUT_FILENO), "disabled color must stay off");
    require(std::string_view(ansi(Tone::Red, false)).empty(), "ansi disabled returns empty");
    require(!std::string_view(ansi(Tone::Green, true)).empty(), "ansi enabled returns escape");
    require(!hint_for_error("SSH stream closed").empty(), "known errors return actionable hints");
    set_color_disabled(false);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "--io") return probe(argv[1], std::stoi(argv[2]));
    if (argc == 2 && (std::string(argv[1]) == "--orphan" || std::string(argv[1]) == "--fd3")) {
        return probe(argv[1], -1);
    }
    try {
        Scratch scratch;
        verify(fs::absolute(argv[0]).string(), scratch.path);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
