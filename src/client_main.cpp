#include "s01/local_worker.hpp"

#include "protocol/bytes.hpp"
#include "s01/child_process.hpp"

#include <charconv>
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <set>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;
using namespace xgshell::s01;
using namespace xgshell::s01::local;
using xgshell::protocol::append;
using xgshell::protocol::Reader;

volatile std::sig_atomic_t interrupted = 0;
void interrupt(int) { interrupted = 1; }

bool signals() {
    struct sigaction ignore{};
    ignore.sa_handler = SIG_IGN;
    ::sigemptyset(&ignore.sa_mask);
    if (::sigaction(SIGPIPE, &ignore, nullptr) != 0) return false;
    struct sigaction action{};
    action.sa_handler = interrupt;
    ::sigemptyset(&action.sa_mask);
    return ::sigaction(SIGINT, &action, nullptr) == 0 &&
           ::sigaction(SIGTERM, &action, nullptr) == 0;
}

void usage(std::ostream& out) {
    out << "Usage: xgshell [options] DEST -- PROGRAM [ARG ...]\n"
           "       xgshell [options] --exec-path /absolute/PATH DEST -- [ARG ...]\n"
           "       xgshell attach SESSION_ID\n"
           "       xgshell status SESSION_ID\n"
           "       xgshell stats SESSION_ID [--jsonl] [--once]\n"
           "Options: --detach --app-output --debug --show-damage --geometry WIDTHxHEIGHT\n"
           "         --audio=opus|lossless|off --mic --quality=auto|lossless|video --video\n"
           "         --renderer=auto|gpu|cpu --scale=auto|stretch --reconnect-timeout SECONDS\n"
           "         --no-reconnect --no-tray --startup-timeout SECONDS --wait-forever --help --version\n"
           "  --show-damage  Flash committed image regions green for 200 ms (QA only).\n";
}

int error(const char* detail, int code = 1) {
    std::cerr << "xgshell: " << detail << '\n';
    return code;
}

std::optional<unsigned> number(std::string_view digits) {
    if (digits.empty()) return {};
    unsigned result = 0;
    const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size() || result == 0) return {};
    return result;
}

bool parse_launch(int argc, char** argv, LaunchOptions& options) {
    options.request.request = 1;
    options.request.width = 1920;
    options.request.height = 1080;
    std::set<std::string_view> seen;
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; ++i) {
        const std::string_view raw_flag(argv[i]);
        const auto eq = raw_flag.find('=');
        const std::string_view flag = eq == raw_flag.npos ? raw_flag : raw_flag.substr(0, eq);
        const std::optional<std::string_view> inline_val =
            eq == raw_flag.npos ? std::nullopt : std::optional<std::string_view>(raw_flag.substr(eq + 1));
        if (!seen.insert(flag).second) return false;
        const auto take_value = [&]() -> std::optional<std::string_view> {
            if (inline_val) return inline_val;
            if (++i >= argc) return std::nullopt;
            return std::string_view(argv[i]);
        };
        if (flag == "--detach" && !inline_val) options.detach = true;
        else if (flag == "--app-output" && !inline_val) options.request.app_output = true;
        else if (flag == "--show-damage" && !inline_val) options.show_damage = true;
        else if (flag == "--debug" && !inline_val) options.request.debug = true;
        else if (flag == "--wait-forever" && !inline_val) options.timing.wait_forever = true;
        else if (flag == "--mic" && !inline_val) options.mic = true;
        else if (flag == "--no-tray" && !inline_val) options.no_tray = true;
        else if (flag == "--no-reconnect" && !inline_val) options.reconnect_timeout = 0;
        else if (flag == "--video" && !inline_val) options.quality = QualityMode::Video;
        else if (flag == "--audio") {
            const auto value = take_value();
            if (!value) return false;
            if (*value == "opus" || *value == "fast") options.audio = AudioMode::Opus;
            else if (*value == "lossless") options.audio = AudioMode::Lossless;
            else if (*value == "off") options.audio = AudioMode::Off;
            else return false;
        } else if (flag == "--quality") {
            const auto value = take_value();
            if (!value) return false;
            if (*value == "auto") options.quality = QualityMode::Auto;
            else if (*value == "lossless") options.quality = QualityMode::Lossless;
            else if (*value == "video") options.quality = QualityMode::Video;
            else return false;
        } else if (flag == "--renderer") {
            const auto value = take_value();
            if (!value) return false;
            if (*value == "auto") options.renderer = 0;
            else if (*value == "gpu") options.renderer = 1;
            else if (*value == "cpu") options.renderer = 2;
            else return false;
        } else if (flag == "--scale") {
            const auto value = take_value();
            if (!value) return false;
            if (*value == "auto") options.scale_mode = 0;
            else if (*value == "stretch" || *value == "zoom") options.scale_mode = 1;
            else return false;
        } else if (flag == "--reconnect-timeout") {
            const auto value = take_value();
            if (!value) return false;
            if (*value == "0") {
                options.reconnect_timeout = 0;
            } else {
                const auto seconds = number(*value);
                if (!seconds || *seconds > 3600) return false;
                options.reconnect_timeout = static_cast<std::uint16_t>(*seconds);
            }
        } else if (flag == "--exec-path" || flag == "--geometry" || flag == "--startup-timeout") {
            const auto value = take_value();
            if (!value) return false;
            if (flag == "--exec-path") {
                options.request.absolute_path = true;
                options.request.executable = *value;
            } else if (flag == "--startup-timeout") {
                const auto seconds = number(*value);
                if (!seconds || *seconds > 86400) return false;
                options.timing.first_content = std::chrono::seconds(*seconds);
            } else {
                const auto sep = value->find('x');
                if (sep == value->npos) return false;
                const auto width = number(value->substr(0, sep)), height = number(value->substr(sep + 1));
                if (!width || !height) return false;
                options.request.width = *width;
                options.request.height = *height;
                options.custom_geometry = true;
            }
        } else return false;
    }
    if (options.timing.wait_forever && seen.count("--startup-timeout")) return false;
    if (seen.count("--no-reconnect") && seen.count("--reconnect-timeout")) return false;
    if (seen.count("--video") && seen.count("--quality")) return false;
    if (i + 1 >= argc || !valid_ssh_destination(argv[i]) || std::string_view(argv[i + 1]) != "--") return false;
    options.destination = argv[i];
    i += 2;
    if (!options.request.absolute_path) {
        if (i >= argc) return false;
        options.request.executable = argv[i++];
    }
    for (; i < argc; ++i) options.request.arguments.emplace_back(argv[i]);
    xgshell::protocol::LaunchRequest checked;
    return xgshell::protocol::parse_launch(xgshell::protocol::payload_for(options.request),
               xgshell::protocol::reference_profile, checked) == xgshell::protocol::WireError::None;
}

void show_detail(Reader& reader) {
    const auto text = reader.counted();
    if (text.empty()) return;
    std::cerr << "xgshell: ";
    for (const unsigned char byte : text) {
        std::cerr << (byte >= 32 && byte <= 126 ? static_cast<char>(byte) : '?');
    }
    std::cerr << '\n';
}

void status_line(const SessionId& id, const Message& message) {
    Reader fields(std::string_view(message.body).substr(id.size()));
    const auto stage = fields.u16();
    const auto attached = fields.u8();
    std::cout << id_text(id) << " stage=" << stage << " attached=" << (attached ? "yes" : "no") << '\n';
}

void request_end(Connection& connection, const SessionId& id) {
    Message stop{Kind::Terminate, id_body(id)};
    append(stop.body, std::uint16_t{1});
    connection.send(stop);
}

// Tracks startup and exit on the attached terminal and fails if cleanup confirmation is missing.
int terminal(Connection& connection, const SessionId& id, bool starting, bool detach,
             bool debug, Deadline startup_due, bool* detached = nullptr) {
    std::optional<Deadline> stopping;
    for (;;) {
        const auto now = Clock::now();
        if (interrupted && !stopping) {
            request_end(connection, id);
            stopping = now + 28s;
        }
        if ((stopping && now >= *stopping) || (starting && now >= startup_due)) {
            return error("local session outcome deadline expired");
        }
        if (connection.flush() == Progress::Closed) return error("local session disconnected");
        Message message{};
        const auto input = connection.receive(message);
        if (input == Progress::Wait) {
            wait_fd(connection.fd(), connection.pending() ? POLLIN | POLLOUT : POLLIN, now + 30ms);
            continue;
        }
        if (input != Progress::Ready) return error("local session closed before its outcome");
        if (message.kind == Kind::Diagnostic) {
            Reader fields(message.body);
            fields.u8();
            if (debug) show_detail(fields);
            continue;
        }
        if (message.kind == Kind::Reject) {
            Reader fields(message.body);
            fields.u16();
            show_detail(fields);
            return 1;
        }
        if (!matches_id(message.body, id)) return error("local session identity mismatch");
        Reader fields(std::string_view(message.body).substr(id.size()));
        if (starting && message.kind == Kind::StartupResult) {
            const auto outcome = fields.u8();
            fields.u16();
            if (outcome != 0) {
                show_detail(fields);
                return 1;
            }
            if (detach && !stopping) {
                std::cout << id_text(id) << '\n';
                if (detached) *detached = true;
                return 0;
            }
            std::cerr << "XGshell session " << id_text(id) << '\n';
            starting = false;
        } else if (!starting && message.kind == Kind::Status) {
            status_line(id, message);
        } else if (!starting && message.kind == Kind::SessionEnded) {
            fields.u64();
            const auto outcome = fields.u16();
            const auto result = fields.i32();
            if (fields.u8() != 0) return error("session cleanup could not be confirmed");
            if (outcome == 2) return 0;
            if (outcome == 1) return static_cast<int>(result < 0 ? 128 - result : result);
            return error("remote session failed");
        } else {
            return error("unexpected local session message");
        }
    }
}

Fd standard_safe_fd(int fd) {
    if (fd > STDERR_FILENO) return Fd(fd);
    Fd original(fd);
    return Fd(::fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1));
}

bool reap(OwnedProcess& child) {
    std::optional<int> status;
    for (const auto deadline = Clock::now() + 28s; Clock::now() < deadline;) {
        if (!child_exit(child, status, nullptr)) return false;
        if (status) return !stop_child(child, 100, 1000);
        std::this_thread::sleep_for(10ms);
    }
    stop_child(child, 300, 1000);
    return false;
}

int start_worker(LaunchOptions options) {
    const auto id = make_id();
    if (!id || !signals()) return error("could not initialize the local session");
    options.id = *id;
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) {
        return error("could not create the inherited control socket");
    }
    auto launcher = standard_safe_fd(pair[0]);
    auto control = standard_safe_fd(pair[1]);
    if (!launcher || !control || !trusted_peer(launcher.get(), ::geteuid())) {
        return error("could not authenticate the inherited control socket");
    }
    OwnedProcess child;
    child.kind = ProcessKind::LocalWorker;
    child.label = "local worker";
    if (!spawn_child(child, {"/proc/self/exe", "--worker-v1"}, {}, -1, control.get(), nullptr)) {
        return error("could not start the local worker");
    }
    control.reset();
    int result = 1;
    bool detached = false;
    {
        if (send_launch(launcher.get(), options, Clock::now() + 5s)) {
            Connection endpoint(std::move(launcher), true);
            const auto due = options.timing.wait_forever ? Deadline::max() :
                Clock::now() + options.timing.ssh_start + options.timing.display_start +
                options.timing.first_content + options.timing.shutdown + 5s;
            result = terminal(endpoint, *id, true, options.detach, options.request.debug, due, &detached);
        } else {
            launcher.reset();
            error("the worker could not receive the launch parameters");
        }
    }
    if (detached) return result;
    if (!reap(child)) return error("local worker cleanup could not be confirmed");
    return result;
}

int existing(Kind op, const SessionId& id, SessionStats* stats = nullptr) {
    Directory directory;
    if (!signals() || !directory.open(false)) return error("could not locate the private session directory");
    const auto until = Clock::now() + (op == Kind::Attach ? 10s : 5s);
    auto socket = directory.connect(id, until);
    if (!socket) return error("session not found or unable to authenticate its socket");
    Connection endpoint(std::move(socket), true);
    Message answer{};
    if (!endpoint.send({op, id_body(id)}) || !flush_until(endpoint, until) ||
        !receive_until(endpoint, answer, until)) return error("local session request failed or timed out");
    if (answer.kind == Kind::Reject) {
        Reader fields(answer.body);
        fields.u16();
        show_detail(fields);
        return 1;
    }
    if (!matches_id(answer.body, id)) return error("local session identity mismatch");
    if (op == Kind::StatsQuery && stats && read_stats(answer, id, *stats)) return 0;
    if (op == Kind::StatusQuery && answer.kind == Kind::Status) {
        status_line(id, answer);
        return 0;
    }
    if (op == Kind::Attach && answer.kind == Kind::Accept) {
        if (!receive_until(endpoint, answer, until) || answer.kind != Kind::Status || !matches_id(answer.body, id)) {
            return error("local session did not finish attaching");
        }
        status_line(id, answer);
        return terminal(endpoint, id, false, false, true, Deadline::max());
    }
    return error("invalid response to the local session request");
}

int monitor(int argc, char** argv) {
    const auto id = argc >= 3 ? parse_id(argv[2]) : std::nullopt;
    if (!id) return error("expected a 32-digit lowercase session ID", 2);
    bool once = false, json = false;
    for (int i = 3; i < argc; ++i) {
        const std::string_view flag = argv[i];
        if (flag == "--once" && !once) once = true;
        else if (flag == "--jsonl" && !json) json = true;
        else return error("expected optional --once and --jsonl", 2);
    }
    std::optional<SessionStats> previous;
    while (!interrupted) {
        SessionStats current;
        // Use a fresh read-only socket per poll so closing stdout never stops the session.
        if (existing(Kind::StatsQuery, *id, &current)) {
            if (interrupted) return 0;
            if (previous) return error("monitor lost contact with worker (session ended or unavailable)");
            return 1;
        }
        print_stats(std::cout, *id, current, previous ? &*previous : nullptr, json);
        if (!std::cout) return error("could not write statistics");
        if (once) break;
        previous = current;
        for (int i = 0; i < 20 && !interrupted; ++i) std::this_thread::sleep_for(50ms);
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--worker-v1") return worker_main(3);
        if (argc == 2 && std::string_view(argv[1]) == "--help") {
            usage(std::cout);
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--version") {
            std::cout << "XGshell wire v1\n";
            return 0;
        }
        if (argc >= 2 && std::string_view(argv[1]) == "stats") return monitor(argc, argv);
        if (argc >= 2 && (std::string_view(argv[1]) == "attach" || std::string_view(argv[1]) == "status")) {
            const auto id = argc == 3 ? parse_id(argv[2]) : std::nullopt;
            if (!id) return error("expected a 32-digit lowercase session ID", 2);
            return existing(std::string_view(argv[1]) == "attach" ? Kind::Attach : Kind::StatusQuery, *id);
        }
        LaunchOptions options;
        if (parse_launch(argc, argv, options)) return start_worker(std::move(options));
        usage(std::cerr);
        return 2;
    } catch (const std::exception&) {
        return error("local session initialization failed");
    }
}
