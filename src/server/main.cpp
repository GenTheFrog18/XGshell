#include "xgshell/server/session_supervisor.hpp"

#include <iostream>
#include <string_view>
#include <sys/stat.h>

namespace {

void print_usage(std::ostream& out) {
    out << "Usage: xgshell-server --stdio-v1\n"
           "       xgshell-server --help | --version\n";
}

}  // namespace

int main(int argc, char** argv) {
    ::umask(0077);
    if (argc == 2) {
        const std::string_view mode(argv[1]);
        if (mode == "--stdio-v1") return xgshell::server::run_controlled_stdio_session({}, true);
        if (mode == "--capture-first-v1") return xgshell::server::run_capture_source();
        if (mode == "--help" || mode == "-h") {
            print_usage(std::cout);
            return 0;
        }
        if (mode == "--version" || mode == "-V") {
            std::cout << "XGshell server wire v1\n";
            return 0;
        }
    }
    if (argc == 3 && std::string_view(argv[1]) == "--readiness-probe-v1") {
        return xgshell::server::run_readiness_probe(argv[2]);
    }
    print_usage(std::cerr);
    return 2;
}
