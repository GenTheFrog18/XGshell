#include "xgshell/s01/session_supervisor.hpp"
#include "xgshell/s01/session_controller.hpp"
#include "xgshell/s02/x11_window_observer.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <chrono>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

struct Options {
    std::string runtime;
    std::string xauthority;
    std::string wm_config;
    std::string xvfb_log;
    std::string wm_log;
    std::string application_log;
    unsigned width = 1920;
    unsigned height = 1080;
    unsigned depth = 24;
    unsigned x_timeout_ms = 15000;
    unsigned wm_timeout_ms = 15000;
    bool keep_runtime = false;
    std::vector<std::string> application;
};

void usage() {
    std::cerr
        << "usage: xgshell-server --runtime-dir DIR --xauthority FILE "
           "--wm-config FILE [options] -- PROGRAM [ARGS...]\n"
        << "options: --width N --height N --depth N --xvfb-log FILE "
           "--wm-log FILE --application-log FILE --keep-runtime\n";
}

bool take_value(int& index, int argc, char** argv, std::string* value) {
    if (index + 1 >= argc) return false;
    *value = argv[++index];
    return true;
}

bool take_unsigned(int& index, int argc, char** argv, unsigned* value) {
    std::string text;
    if (!take_value(index, argc, argv, &text) || text.empty()) return false;
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(text.c_str(), &end, 10);
    if (!end || *end != '\0' || parsed == 0 || parsed > 100000) return false;
    *value = static_cast<unsigned>(parsed);
    return true;
}

bool parse(int argc, char** argv, Options* options) {
    for (int i = 1; i < argc; ++i) {
        const std::string argument(argv[i]);
        if (argument == "--") {
            for (++i; i < argc; ++i) options->application.emplace_back(argv[i]);
            break;
        } else if (argument == "--runtime-dir") {
            if (!take_value(i, argc, argv, &options->runtime)) return false;
        } else if (argument == "--xauthority") {
            if (!take_value(i, argc, argv, &options->xauthority)) return false;
        } else if (argument == "--wm-config") {
            if (!take_value(i, argc, argv, &options->wm_config)) return false;
        } else if (argument == "--xvfb-log") {
            if (!take_value(i, argc, argv, &options->xvfb_log)) return false;
        } else if (argument == "--wm-log") {
            if (!take_value(i, argc, argv, &options->wm_log)) return false;
        } else if (argument == "--application-log") {
            if (!take_value(i, argc, argv, &options->application_log)) return false;
        } else if (argument == "--width") {
            if (!take_unsigned(i, argc, argv, &options->width)) return false;
        } else if (argument == "--height") {
            if (!take_unsigned(i, argc, argv, &options->height)) return false;
        } else if (argument == "--depth") {
            if (!take_unsigned(i, argc, argv, &options->depth)) return false;
        } else if (argument == "--x-timeout-ms") {
            if (!take_unsigned(i, argc, argv, &options->x_timeout_ms)) return false;
        } else if (argument == "--wm-timeout-ms") {
            if (!take_unsigned(i, argc, argv, &options->wm_timeout_ms)) return false;
        } else if (argument == "--keep-runtime") {
            options->keep_runtime = true;
        } else {
            return false;
        }
    }
    return !options->runtime.empty() && !options->xauthority.empty() &&
           !options->wm_config.empty() && !options->application.empty();
}

const char* process_kind_name(xgshell::s01::ProcessKind kind) {
    switch (kind) {
    case xgshell::s01::ProcessKind::ApplicationGroup: return "application-group";
    case xgshell::s01::ProcessKind::WindowManager: return "openbox";
    case xgshell::s01::ProcessKind::Xvfb: return "xvfb";
    case xgshell::s01::ProcessKind::Ssh: return "ssh";
    case xgshell::s01::ProcessKind::LocalWorker: return "local worker";
    }
    return "unknown";
}

void print_processes(const xgshell::s01::SessionSupervisor& supervisor) {
    for (const auto& process : supervisor.processes()) {
        std::cout << "XGS_PROCESS\tkind=" << process_kind_name(process.kind)
                  << "\tpid=" << static_cast<long>(process.pid)
                  << "\tpgid=" << static_cast<long>(process.pgid)
                  << "\tstart_ticks=" << process.start_time_ticks
                  << "\tlabel=" << process.label << '\n';
    }
}

void print_event(const xgshell::s02::SemanticEvent& event) {
    const auto& record = event.record;
    std::cout << "XGS_EVENT\t"
              << xgshell::s02::to_string(event.kind)
              << "\tlifetime=" << event.lifetime_id
              << "\txid=" << record.observation.xid
              << "\trole=" << xgshell::s02::to_string(record.role)
              << "\tstate=" << xgshell::s02::to_string(record.state)
              << "\tcounted=" << (record.counted ? "yes" : "no")
              << "\tmanaged_count=" << event.managed_count
              << "\tepoch=" << record.geometry_epoch
              << "\treason=" << event.reason << '\n';
    std::cout.flush();
}

int finish(xgshell::s01::SessionSupervisor* supervisor, bool keep_runtime,
           int status) {
    const auto report = supervisor->stop_ordered();
    if (!report.complete) {
        for (const auto& error : report.errors) std::cerr << "XGS_CLEANUP_ERROR\t" << error.message << '\n';
        status = status == 0 ? 1 : status;
    }
    if (!keep_runtime && report.complete) {
        std::string error;
        if (!supervisor->cleanup_owned_files(&error)) {
            std::cerr << "XGS_FILE_CLEANUP_ERROR\t" << error << '\n';
            status = status == 0 ? 1 : status;
        }
    }
    return status;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--stdio-v1") {
        return xgshell::s01::run_controlled_stdio_session({}, true);
    }
    if (argc == 2 && std::string_view(argv[1]) == "--capture-first-v1") {
        return xgshell::s01::run_capture_source();
    }
    if (argc == 3 && std::string_view(argv[1]) == "--readiness-probe-v1") {
        return xgshell::s01::run_readiness_probe(argv[2]);
    }
    Options options;
    if (!parse(argc, argv, &options)) {
        usage();
        return 2;
    }

    if (options.xvfb_log.empty()) options.xvfb_log = options.runtime + "/xvfb.log";
    if (options.wm_log.empty()) options.wm_log = options.runtime + "/openbox.log";
    ::umask(0077);

    xgshell::s01::SessionResources resources;
    resources.xauthority = options.xauthority;
    resources.wm_config = options.wm_config;
    resources.runtime_directory = options.runtime;
    resources.xvfb_log = options.xvfb_log;
    resources.wm_log = options.wm_log;
    resources.application_log = options.application_log;
    xgshell::s01::SessionSupervisor supervisor(resources);

    auto fail = [&supervisor, &options](const std::string& message) {
        std::cerr << "XGS_STARTUP_ERROR\t" << message << '\n';
        return finish(&supervisor, options.keep_runtime, 1);
    };
    std::string error;
    if (!supervisor.start_xvfb(options.width, options.height, options.depth, &error)) {
        return fail(error);
    }
    if (!supervisor.wait_for_x_ready(options.x_timeout_ms, &error)) return fail(error);
    if (!supervisor.start_openbox(&error)) return fail(error);
    if (!supervisor.wait_for_wm_ready(options.wm_timeout_ms, &error)) return fail(error);

    const auto& session = supervisor.resources();
    ::setenv("DISPLAY", session.display.c_str(), 1);
    ::setenv("XAUTHORITY", session.xauthority.c_str(), 1);
    auto observer = xgshell::s02::X11WindowObserver::open(session.display.c_str(), print_event, &error);
    if (!observer) return fail(error);

    if (!supervisor.launch_application(options.application, &error)) {
        observer.reset();
        return fail(error);
    }
    print_processes(supervisor);
    std::cout << "XGS_SERVER_READY\tdisplay=" << session.display
              << "\tpid=" << static_cast<long>(::getpid()) << '\n';
    std::cout.flush();

    std::optional<int> application_status;
    while (true) {
        if (!observer->poll(&error)) {
            std::cerr << "XGS_DISPLAY_FATAL\t" << error << '\n';
            observer.reset();
            return finish(&supervisor, options.keep_runtime, 1);
        }
        const auto* wm = [&supervisor]() -> const xgshell::s01::OwnedProcess* {
            for (const auto& process : supervisor.processes()) {
                if (process.kind == xgshell::s01::ProcessKind::WindowManager) return &process;
            }
            return nullptr;
        }();
        if (!wm || !supervisor.still_owned(*wm)) {
            std::cerr << "XGS_WM_FATAL\towned Openbox exited unexpectedly\n";
            observer.reset();
            return finish(&supervisor, options.keep_runtime, 1);
        }
        if (!supervisor.application_exit(application_status, &error)) {
            std::cerr << "XGS_APPLICATION_WAIT_ERROR\t" << error << '\n';
            observer.reset();
            return finish(&supervisor, options.keep_runtime, 1);
        }
        if (application_status) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    if (!observer->poll(&error)) {
        std::cerr << "XGS_DISPLAY_FATAL\t" << error << '\n';
        observer.reset();
        return finish(&supervisor, options.keep_runtime, 1);
    }
    observer.reset();
    const int status = application_status.value();
    std::cout << "XGS_SERVER_EXIT\tapplication_status=" << status << '\n';
    std::cout.flush();
    return finish(&supervisor, options.keep_runtime, status);
}
