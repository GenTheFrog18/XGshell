#include "xgshell/server/session_supervisor.hpp"

#include "common/diagnostics.hpp"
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
        if (mode == "--check-v1") {
            using namespace xgshell;
            protocol::SessionCodec codec(protocol::Role::Server, common::server_hello());
            std::string frame;
            if (codec.send_hello(frame) != protocol::WireError::None) return 1;
            std::cout << "XG1 " XGSHELL_BUILD " "
                      << (access("/usr/bin/Xvfb", X_OK) == 0)
                      << (access("/usr/bin/openbox", X_OK) == 0)
                      << (access("/usr/bin/xauth", X_OK) == 0)
                      << common::audio_libraries() << common::audio_socket()
                      << protocol::jpeg_available() << '\n' << frame;
            return std::cout ? 0 : 1;
        }
        if (mode == "--stdio-v1") return xgshell::server::run_controlled_stdio_session({}, true);
        if (mode == "--capture-first-v1") return xgshell::server::run_capture_source();
        if (mode == "--help" || mode == "-h") {
            print_usage(std::cout);
            return 0;
        }
        if (mode == "--version" || mode == "-V") {
            std::cout << "XGshell server " XGSHELL_BUILD "\n";
            return 0;
        }
    }
    if (argc == 3 && std::string_view(argv[1]) == "--readiness-probe-v1") {
        return xgshell::server::run_readiness_probe(argv[2]);
    }
    print_usage(std::cerr);
    return 2;
}
