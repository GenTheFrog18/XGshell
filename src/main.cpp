#include "xgshell/s02/x11_window_observer.hpp"

#include <X11/Xlib.h>

#include <cstdlib>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

namespace {

void print_event(const xgshell::s02::SemanticEvent& event) {
    const auto& record = event.record;
    std::cout << event.lifetime_id << " "
              << xgshell::s02::to_string(event.kind)
              << " xid=" << record.observation.xid
              << " role=" << xgshell::s02::to_string(record.role)
              << " state=" << xgshell::s02::to_string(record.state)
              << " counted=" << (record.counted ? "yes" : "no")
              << " managed_count=" << event.managed_count
              << " epoch=" << record.geometry_epoch;
    if (!event.reason.empty()) std::cout << " reason=" << event.reason;
    std::cout << '\n';
}

}  // namespace

int main(int argc, char** argv) {
    const char* display_name = nullptr;
    bool once = false;
    for (int i = 1; i < argc; ++i) {
        const std::string argument(argv[i]);
        if (argument == "--once") {
            once = true;
        } else if (argument == "--display" && i + 1 < argc) {
            display_name = argv[++i];
        } else {
            std::cerr << "usage: xgshell-s02-observer [--once] [--display DISPLAY]\n";
            return 2;
        }
    }

    auto observer = xgshell::s02::X11WindowObserver::open(display_name, print_event);
    if (!observer) {
        std::cerr << "xgshell-s02-observer: cannot open X display\n";
        return 1;
    }
    observer->poll();
    if (once) return 0;
    while (true) {
        // Keep the public loop intentionally small; poll() performs a fresh
        // reconciliation before draining queued events.
        observer->poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}
