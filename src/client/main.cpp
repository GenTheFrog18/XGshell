#include "client/monitor.hpp"
#include "client/local_worker.hpp"

#include "common/child_process.hpp"
#include "common/posix_utils.hpp"
#include "common/terminal_ui.hpp"
#include "protocol/bytes.hpp"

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
using namespace xgshell::client;
using xgshell::common::OwnedProcess;
using xgshell::common::ProcessKind;
using xgshell::common::Tone;
using xgshell::common::adopt_above_stderr;
using xgshell::common::ansi;
using xgshell::common::color_enabled;
using xgshell::common::print_debug_line;
using xgshell::common::print_error;
using xgshell::common::print_status;
using xgshell::common::reap_child;
using xgshell::common::set_color_disabled;
using xgshell::common::spawn_child;
using xgshell::common::stop_child;
using xgshell::protocol::Reader;
using xgshell::protocol::append;
using xgshell::transport::valid_ssh_destination;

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

void usage(std::ostream& out, int fd) {
    const bool c = color_enabled(fd);
    out << ansi(Tone::Bold, c) << "XGshell" << ansi(Tone::Reset, c)
        << " - run remote Linux desktop apps over SSH\n\n"
        << ansi(Tone::Bold, c) << "Usage" << ansi(Tone::Reset, c) << "\n"
        << "  xgshell [options] DEST -- PROGRAM [ARG ...]\n"
        << "  xgshell [options] --exec-path /abs/PATH DEST -- [ARG ...]\n"
        << "  xgshell check DEST          Verify installation and SSH\n  xgshell list                List local sessions\n  xgshell attach SESSION_ID\n  xgshell status SESSION_ID\n  xgshell stats                 Open session monitor\n  xgshell stats SESSION_ID [--jsonl] [--once] [--no-color]\n\n"
        << ansi(Tone::Bold, c) << "Display and sound" << ansi(Tone::Reset, c) << "\n"
        << "  --resize=auto|stretch      Resize remote app or zoom window (default: auto, alias: --scale)\n"
        << "  --size=WxH                 Set remote display size (alias: --geometry)\n"
        << "  --quality=auto|lossless|video  Smart video or lossless pixels (default: lossless, --video selects video)\n"
        << "  --renderer=auto|gpu|cpu    Pick GPU or CPU drawing (default: auto)\n"
        << "  --sound=opus|lossless|off  App audio mode (default: off, alias: --audio)\n"
        << "  --mic                      Forward local microphone (off by default)\n\n"
        << ansi(Tone::Bold, c) << "Connection and session" << ansi(Tone::Reset, c) << "\n"
        << "  --reconnect=SECONDS|off    Auto-reconnect window (default: off, aliases: --reconnect-timeout, --no-reconnect)\n"
        << "  --detach                   Run in the background and print session ID\n"
        << "  --no-tray                  Hide system tray icon\n"
        << "  --startup-timeout SECONDS  Wait limit for first window (or --wait-forever)\n\n"
        << ansi(Tone::Bold, c) << "Diagnostics" << ansi(Tone::Reset, c) << "\n"
        << "  --app-output               Request remote program output\n"
        << "  --hud                      Show live corner HUD overlay (toggle anytime with Ctrl+Alt+D)\n"
        << "  --damage-overlay           Flash updated pixel boxes green (alias: --show-damage)\n"
        << "  -v, --verbose              Show live SSH diagnostic lines (alias: --debug)\n"
        << "  --no-color                 Disable terminal colors (also honors NO_COLOR)\n"
        << "  -h, --help  |  -V, --version\n";
}

int fail_msg(std::string_view detail, int code = 1) {
    print_error(std::cerr, STDERR_FILENO, detail);
    return code;
}

std::optional<unsigned> number(std::string_view digits) {
    if (digits.empty()) return {};
    unsigned result = 0;
    const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size() || result == 0) return {};
    return result;
}

std::string_view canonical_group(std::string_view flag) noexcept {
    if (flag == "--sound" || flag == "--audio") return "--sound";
    if (flag == "--resize" || flag == "--scale") return "--resize";
    if (flag == "--size" || flag == "--geometry") return "--size";
    if (flag == "--damage-overlay" || flag == "--show-damage") return "--damage-overlay";
    if (flag == "-v" || flag == "--verbose" || flag == "--debug") return "--verbose";
    if (flag == "--reconnect" || flag == "--reconnect-timeout" || flag == "--no-reconnect") return "--reconnect";
    return flag;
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
        if (!seen.insert(canonical_group(flag)).second) return false;
        const auto take_value = [&]() -> std::optional<std::string_view> {
            if (inline_val) return inline_val;
            if (++i >= argc) return std::nullopt;
            return std::string_view(argv[i]);
        };
        if (flag == "--detach" && !inline_val) options.detach = true;
        else if (flag == "--app-output" && !inline_val) options.request.app_output = true;
        else if ((flag == "--show-damage" || flag == "--damage-overlay") && !inline_val) options.show_damage = true;
        else if (flag == "--hud" && !inline_val) options.show_hud = true;
        else if ((flag == "--debug" || flag == "--verbose" || flag == "-v") && !inline_val) options.request.debug = true;
        else if (flag == "--wait-forever" && !inline_val) options.timing.wait_forever = true;
        else if (flag == "--mic" && !inline_val) options.mic = true;
        else if (flag == "--no-tray" && !inline_val) options.no_tray = true;
        else if (flag == "--no-color" && !inline_val) set_color_disabled(true);
        else if (flag == "--no-reconnect" && !inline_val) options.reconnect_timeout = 0;
        else if (flag == "--video" && !inline_val) options.quality = QualityMode::Video;
        else if (flag == "--audio" || flag == "--sound") {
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
        } else if (flag == "--scale" || flag == "--resize") {
            const auto value = take_value();
            if (!value) return false;
            if (*value == "auto") options.scale_mode = 0;
            else if (*value == "stretch" || *value == "zoom") options.scale_mode = 1;
            else return false;
        } else if (flag == "--reconnect-timeout" || flag == "--reconnect") {
            const auto value = take_value();
            if (!value) return false;
            if (*value == "0" || *value == "off") {
                options.reconnect_timeout = 0;
            } else {
                const auto seconds = number(*value);
                if (!seconds || *seconds > 3600) return false;
                options.reconnect_timeout = static_cast<std::uint16_t>(*seconds);
            }
        } else if (flag == "--exec-path" || flag == "--geometry" || flag == "--size" || flag == "--startup-timeout") {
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

void show_detail(Reader& reader, bool diagnostic) {
    const auto text = reader.counted();
    if (text.empty()) return;
    if (diagnostic) {
        print_debug_line(std::cerr, STDERR_FILENO, "ssh", text);
    } else {
        std::string safe;
        safe.reserve(text.size());
        for (const unsigned char byte : text) {
            safe.push_back(byte >= 32 && byte <= 126 ? static_cast<char>(byte) : '?');
        }
        print_error(std::cerr, STDERR_FILENO, safe);
    }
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
    const bool tty = !detach && ::isatty(STDERR_FILENO) == 1;
    if (starting && tty) print_status(std::cerr, STDERR_FILENO, Tone::Cyan, "Connecting", "starting remote app...");
    for (;;) {
        const auto now = Clock::now();
        if (interrupted && !stopping) {
            if (tty) print_status(std::cerr, STDERR_FILENO, Tone::Yellow, "Closing", "stopping session cleanly...");
            request_end(connection, id);
            stopping = now + 15s;
        }
        if ((stopping && now >= *stopping) || (starting && now >= startup_due)) {
            return fail_msg("local session outcome deadline expired");
        }
        if (connection.flush() == Progress::Closed) return fail_msg("local session disconnected");
        Message message{};
        const auto input = connection.receive(message);
        if (input == Progress::Wait) {
            wait_fd(connection.fd(), connection.pending() ? POLLIN | POLLOUT : POLLIN, now + 30ms);
            continue;
        }
        if (input != Progress::Ready) return fail_msg("local session closed before its outcome");
        if (message.kind == Kind::Diagnostic) {
            Reader fields(message.body);
            fields.u8();
            if (debug) show_detail(fields, true);
            continue;
        }
        if (message.kind == Kind::Reject) {
            Reader fields(message.body);
            fields.u16();
            show_detail(fields, false);
            return 1;
        }
        if (!matches_id(message.body, id)) return fail_msg("local session identity mismatch");
        Reader fields(std::string_view(message.body).substr(id.size()));
        if (starting && message.kind == Kind::StartupResult) {
            const auto outcome = fields.u8();
            fields.u16();
            if (outcome != 0) {
                show_detail(fields, false);
                return 1;
            }
            if (detach && !stopping) {
                std::cout << id_text(id) << '\n';
                if (detached) *detached = true;
                return 0;
            }
            if (tty) {
                print_status(std::cerr, STDERR_FILENO, Tone::Green, "Connected",
                             "session " + id_text(id) + " (Ctrl+Alt+D HUD, Ctrl+Alt+M menu)");
            } else {
                std::cerr << "XGshell session " << id_text(id) << '\n';
            }
            starting = false;
        } else if (!starting && message.kind == Kind::Status) {
            status_line(id, message);
        } else if (!starting && message.kind == Kind::SessionEnded) {
            fields.u64();
            const auto outcome = fields.u16();
            const auto result = fields.i32();
            if (fields.u8() != 0) return fail_msg("session cleanup could not be confirmed");
            if (outcome == 2) return 0;
            if (outcome == 1) return static_cast<int>(result < 0 ? 128 - result : result);
            return fail_msg("remote session failed");
        } else {
            return fail_msg("unexpected local session message");
        }
    }
}

bool reap_worker(OwnedProcess& child) {
    if (reap_child(child, 15000)) return true;
    stop_child(child, 250, 500);
    return false;
}

int start_worker(LaunchOptions options) {
    const auto id = make_id();
    if (!id || !signals()) return fail_msg("could not initialize the local session");
    options.id = *id;
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) {
        return fail_msg("could not create the inherited control socket");
    }
    Fd launcher, control;
    if (!adopt_above_stderr(launcher, pair[0]) || !adopt_above_stderr(control, pair[1]) ||
        !trusted_peer(launcher.get(), ::geteuid())) {
        return fail_msg("could not authenticate the inherited control socket");
    }
    OwnedProcess child;
    child.kind = ProcessKind::LocalWorker;
    child.label = "local worker";
    if (!spawn_child(child, {"/proc/self/exe", "--worker-v1"}, {}, -1, control.get(), nullptr)) {
        return fail_msg("could not start the local worker");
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
            print_error(std::cerr, STDERR_FILENO, "the worker could not receive the launch parameters");
        }
    }
    if (detached) return result;
    if (!reap_worker(child)) return fail_msg("local worker cleanup could not be confirmed");
    return result;
}

int existing(Kind op, const SessionId& id, SessionStats* stats = nullptr) {
    Directory directory;
    if (!signals() || !directory.open(false)) return fail_msg("could not locate the private session directory");
    const auto until = Clock::now() + (op == Kind::Attach ? 10s : 5s);
    auto socket = directory.connect(id, until);
    if (!socket) return fail_msg("session not found or unable to authenticate its socket");
    Connection endpoint(std::move(socket), true);
    Message answer{};
    if (!endpoint.send({op, id_body(id)}) || !flush_until(endpoint, until) ||
        !receive_until(endpoint, answer, until)) return fail_msg("local session request failed or timed out");
    if (answer.kind == Kind::Reject) {
        Reader fields(answer.body);
        fields.u16();
        show_detail(fields, false);
        return 1;
    }
    if (!matches_id(answer.body, id)) return fail_msg("local session identity mismatch");
    if (op == Kind::StatsQuery && stats && read_stats(answer, id, *stats)) return 0;
    if (op == Kind::StatusQuery && answer.kind == Kind::Status) {
        status_line(id, answer);
        return 0;
    }
    if (op == Kind::Attach && answer.kind == Kind::Accept) {
        if (!receive_until(endpoint, answer, until) || answer.kind != Kind::Status || !matches_id(answer.body, id)) {
            return fail_msg("local session did not finish attaching");
        }
        status_line(id, answer);
        return terminal(endpoint, id, false, false, true, Deadline::max());
    }
    return fail_msg("invalid response to the local session request");
}

int monitor(int argc, char** argv) {
    const auto id = argc >= 3 ? parse_id(argv[2]) : std::nullopt;
    if (!id) return fail_msg("expected a 32-digit lowercase session ID", 2);
    bool once = false, json = false;
    for (int i = 3; i < argc; ++i) {
        const std::string_view flag = argv[i];
        if (flag == "--once" && !once) once = true;
        else if (flag == "--jsonl" && !json) json = true;
        else if (flag == "--no-color") set_color_disabled(true);
        else return fail_msg("expected optional --once, --jsonl, or --no-color", 2);
    }
    const bool use_color = !json && color_enabled(STDOUT_FILENO);
    std::optional<SessionStats> previous;
    while (!interrupted) {
        SessionStats current;
        // Use a fresh read-only socket per poll so closing stdout never stops the session.
        if (existing(Kind::StatsQuery, *id, &current)) {
            if (interrupted) return 0;
            if (previous) return fail_msg("monitor lost contact with worker (session ended or unavailable)");
            return 1;
        }
        print_stats(std::cout, *id, current, previous ? &*previous : nullptr, json, use_color);
        if (!std::cout) return fail_msg("could not write statistics");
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
        if (argc == 2 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h")) {
            usage(std::cout, STDOUT_FILENO);
            return 0;
        }
        if (argc == 2 && (std::string_view(argv[1]) == "--version" || std::string_view(argv[1]) == "-V")) {
            std::cout << "XGshell client " XGSHELL_BUILD "\n";
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "list") return list_sessions();
        if (argc == 3 && std::string_view(argv[1]) == "check") {
            if (!valid_ssh_destination(argv[2])) return fail_msg("usage: xgshell check DEST", 2);
            if (!signals()) return fail_msg("cannot install signal handlers");
            return check_destination(argv[2], [] { return interrupted != 0; });
        }
        if (argc >= 2 && std::string_view(argv[1]) == "stats") return argc == 2 ? open_monitor(argc, argv) : monitor(argc, argv);
        if (argc >= 2 && (std::string_view(argv[1]) == "attach" || std::string_view(argv[1]) == "status")) {
            const auto id = argc == 3 ? parse_id(argv[2]) : std::nullopt;
            if (!id) return fail_msg("expected a 32-digit lowercase session ID", 2);
            return existing(std::string_view(argv[1]) == "attach" ? Kind::Attach : Kind::StatusQuery, *id);
        }
        LaunchOptions options;
        if (parse_launch(argc, argv, options)) return start_worker(std::move(options));
        usage(std::cerr, STDERR_FILENO);
        return 2;
    } catch (const std::exception&) {
        return fail_msg("local session initialization failed");
    }
}
