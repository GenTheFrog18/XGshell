#include "client/local_worker.hpp"
#include "client/monitor.hpp"
#include <algorithm>
#include <set>

#include "protocol/bytes.hpp"
#include "common/child_process.hpp"

#include <QJsonDocument>
#include <QJsonObject>
#include <sstream>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;
using namespace xgshell::common;
using namespace xgshell::transport;
using namespace xgshell::client;
using xgshell::protocol::append;
using xgshell::protocol::Reader;
namespace fs = std::filesystem;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Scratch {
    fs::path dir;
    Scratch() {
        auto pattern = (fs::temp_directory_path() / "xgshell-local.XXXXXX").string();
        check(::mkdtemp(pattern.data()) != nullptr, "create workspace fixture directory");
        dir = pattern;
        check(::setenv("XDG_RUNTIME_DIR", dir.c_str(), 1) == 0, "set fixture private runtime");
    }
    ~Scratch() {
        ::unsetenv("XDG_RUNTIME_DIR");
        std::error_code error;
        fs::remove_all(dir, error);
    }
};

struct Child {
    OwnedProcess child;
    explicit Child(const std::vector<std::string>& cmd, int handoff = -1, int log = -1) {
        child.kind = ProcessKind::LocalWorker;
        child.label = "local fixture";
        check(spawn_child(child, cmd, {}, log, handoff, nullptr), "spawn fixture process");
    }
    ~Child() { stop_child(child, 250, 1500); }
    int wait() {
        std::optional<int> status;
        for (const auto until = Clock::now() + 3s; !status && Clock::now() < until;) {
            check(child_exit(child, status, nullptr), "read scoped fixture process result");
            if (!status) std::this_thread::sleep_for(10ms);
        }
        check(status.has_value(), "fixture process failed to stop");
        check(!stop_child(child, 200, 1000), "reap fixture process");
        return *status;
    }
};

Message receive(Connection& peer, Kind expected) {
    Message message{};
    check(receive_until(peer, message, Clock::now() + 2s), "receive IPC fixture response");
    check(message.kind == expected, "unexpected IPC fixture response type");
    return message;
}

Connection request(const Directory& directory, const SessionId& address, const SessionId& id, Kind kind) {
    auto fd = directory.connect(address, Clock::now() + 1s);
    check(static_cast<bool>(fd), "connect private status or attach socket");
    Connection connection(std::move(fd), true);
    check(connection.send({kind, id_body(id)}) && flush_until(connection, Clock::now() + 1s),
          "send IPC fixture request");
    return connection;
}

bool attached_status(const Message& status, const SessionId& id) {
    check(matches_id(status.body, id), "returned session identity");
    Reader fields(std::string_view(status.body).substr(id.size()));
    check(fields.u16() == 6, "backend must report fixture running stage");
    return fields.u8() == 1;
}

LaunchOptions launch(bool detach) {
    LaunchOptions options;
    check(options.quality == QualityMode::Lossless && options.audio == AudioMode::Off &&
          !options.mic && !options.show_damage && !options.show_hud && !options.reconnect_timeout &&
          !options.request.debug && !options.custom_geometry && !options.scale_mode && !options.renderer,
          "M8 launch defaults");
    const auto id = make_id();
    check(id.has_value() && parse_id(id_text(*id)) == id, "generate a canonical session ID");
    options.id = *id;
    options.detach = detach;
    options.show_damage = true;
    options.destination = "test-alias";
    options.request.request = 1;
    options.request.absolute_path = true;
    options.request.width = 640;
    options.request.height = 480;
    options.request.executable = "/fixture/with space";
    options.request.arguments = {"", "quote'\"", "$(echo literal)", "--detach", "雪"};
    return options;
}

class FixtureBackend final : public WorkerBackend {
public:
    explicit FixtureBackend(std::string_view mode) : mode_(mode), begin_(Clock::now()) {}
    SessionStats statistics() override {
        SessionStats result;
        result[SessionStats::Uptime] = 2000000;
        result[SessionStats::Full] = 3;
        return result;
    }
    WorkerState advance(Deadline now) override {
        WorkerState state;
        if (stopped_) {
            state.ended = state.stopping = true;
            state.exit = {RemoteExitKind::Stopped, 0, true};
            return state;
        }
        if (mode_ == "fail" && now >= begin_ + 100ms) {
            state.ended = true;
            state.error = 9;
            state.detail = "fixture ended without accepted content";
            state.exit.cleanup_complete = true;
            return state;
        }
        state.accepted_content = now >= begin_ + 400ms;
        state.stage = state.accepted_content ? 6 : 5;
        if (mode_ == "normal" && now >= begin_ + 1500ms) {
            state.ended = true;
            state.exit = {RemoteExitKind::Normal, 201, true};
        }
        return state;
    }
    void stop(unsigned, Deadline) override { stopped_ = true; }
private:
    std::string_view mode_;
    Deadline begin_;
    bool stopped_ = false;
};

int fixture(std::string_view mode) {
    ::umask(0077);
    Fd fd(3);
    check(::fcntl(fd.get(), F_SETFD, FD_CLOEXEC) == 0 && trusted_peer(fd.get(), ::geteuid()),
          "authenticate fixture's inherited channel");
    LaunchOptions options;
    check(receive_launch(fd.get(), options, Clock::now() + 1s), "decode inherited structured launch");
    check(xgshell::protocol::payload_for(options.request) == xgshell::protocol::payload_for(launch(false).request) &&
          options.destination == "test-alias" && options.show_damage &&
          options.quality == QualityMode::Lossless && options.audio == AudioMode::Off &&
          !options.mic && !options.reconnect_timeout, "local damage option preserves remote launch");
    FixtureBackend backend(mode);
    return serve_worker(Connection(std::move(fd), false), options, backend);
}

struct Running {
    std::unique_ptr<Child> child;
    std::optional<Connection> launcher;
    LaunchOptions options;
    Running(const char* test, bool detach, const char* mode) : options(launch(detach)) {
        int pair[2];
        check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0, "create private socket pair");
        Fd local(pair[0]), inherited(pair[1]);
        check(trusted_peer(local.get(), ::geteuid()) && !trusted_peer(local.get(), ::geteuid() + 1),
              "enforce the peer UID");
        child = std::make_unique<Child>(std::vector<std::string>{test, "--fixture", mode}, inherited.get());
        inherited.reset();
        check(send_launch(local.get(), options, Clock::now() + 1s), "write inherited structured launch");
        launcher.emplace(std::move(local), true);
    }
    void ready() {
        auto message = receive(*launcher, Kind::StartupResult);
        check(matches_id(message.body, options.id) && message.body[16] == 0, "explicit local acceptance");
    }
};

void terminate(Connection& endpoint, const SessionId& id) {
    Message stop{Kind::Terminate, id_body(id)};
    append(stop.body, std::uint16_t{1});
    check(endpoint.send(stop) && flush_until(endpoint, Clock::now() + 1s), "deliver scoped termination");
    const auto message = receive(endpoint, Kind::SessionEnded);
    Reader fields(std::string_view(message.body).substr(id.size()));
    fields.u64();
    check(matches_id(message.body, id) && fields.u16() == 2 && fields.i32() == 0 &&
          fields.u8() == 0, "explicitly stopped and cleaned up");
}

void detach_and_attach(const char* test) {
    Scratch scratch;
    Running run(test, true, "hold");
    const auto& id = run.options.id;
    Directory directory;
    check(!directory.open(false), "public endpoint visible before accepted content");
    run.ready();
    run.launcher.reset();
    check(directory.open(false), "published owner-private directory");
    {
        auto query = request(directory, id, id, Kind::StatusQuery);
        check(!attached_status(receive(query, Kind::Status), id), "STATUS acquired the attachment");
    }
    {
        auto stale = request(directory, id, *make_id(), Kind::Attach);
        receive(stale, Kind::Reject);
    }
    auto first = request(directory, id, id, Kind::Attach);
    auto second = request(directory, id, id, Kind::Attach);
    check(matches_id(receive(first, Kind::Accept).body, id), "first attachment identity");
    check(attached_status(receive(first, Kind::Status), id), "accepted attachment status");
    receive(second, Kind::Reject);
    auto query = request(directory, id, id, Kind::StatusQuery);
    check(attached_status(receive(query, Kind::Status), id), "read-only query disturbed the attachment");
    terminate(first, id);
    check(run.child->wait() == 0 && !directory.connect(id, Clock::now() + 1s),
          "worker did not remove its exact socket on termination");
}

void launcher_loss_and_attach_loss(const char* test) {
    Scratch scratch;
    {
        Running before(test, true, "hold");
        before.launcher.reset();
        check(before.child->wait() == 0, "loss of pending launcher failed to stop the worker");
        check(!fs::exists(scratch.dir / "xgshell" / id_text(before.options.id)), "early launcher loss published socket");
    }
    {
        Running attached(test, false, "hold");
        attached.ready();
        Directory lookup;
        check(lookup.open(false), "locate attached launch");
        auto reject = request(lookup, attached.options.id, attached.options.id, Kind::Attach);
        receive(reject, Kind::Reject);
        attached.launcher.reset();
        check(attached.child->wait() == 0, "loss of original attachment failed to stop the worker");
    }
    {
        Running detached(test, true, "hold");
        detached.ready();
        detached.launcher.reset();
        Directory lookup;
        check(lookup.open(false), "locate detached worker");
        {
            auto attachment = request(lookup, detached.options.id, detached.options.id, Kind::Attach);
            receive(attachment, Kind::Accept);
            receive(attachment, Kind::Status);
        }
        check(detached.child->wait() == 0 &&
              !lookup.connect(detached.options.id, Clock::now() + 1s), "loss of reattachment failed to remove socket");
    }
}

void startup_failure_and_cli(const char* test, const char* cli) {
    Scratch scratch;
    {
        Running failure(test, true, "fail");
        const auto response = receive(*failure.launcher, Kind::StartupResult);
        check(matches_id(response.body, failure.options.id) && response.body[16] == 1,
              "a remote stage was treated as detach success");
        failure.launcher.reset();
        check(failure.child->wait() == 0 && !fs::exists(scratch.dir / "xgshell"), "failed startup published a socket");
    }
    for (const auto* option : {"--help", "--version"}) {
        Child command({cli, option});
        check(command.wait() == 0, "CLI help or version");
    }
    for (const auto& args : std::vector<std::vector<std::string>>{
             {cli, "--show-damage", "--show-damage", "host", "--", "xterm"},
             {cli, "stats", "../bad"}, {cli, "stats", id_text(*make_id()), "--once", "--once"},
             {cli, "status", "../bad"}, {cli, "--detach", "--detach", "host", "--", "xterm"},
             {cli, "--wait-forever", "--startup-timeout", "2", "host", "--", "xterm"},
             {cli, "--geometry", "640x480junk", "host", "--", "xterm"},
             {cli, "--startup-timeout", "86401", "host", "--", "xterm"},
             {cli, "host", "--", "/bin/true"}}) {
        Child command(args);
        check(command.wait() == 2, "CLI rejected malformed usage");
    }
    // The internal entry cannot be started from a terminal without fd 3.
    Child internal({cli, "--worker-v1"});
    check(internal.wait() == 1, "unbound worker entry must fail");
    Running detached(test, true, "normal");
    detached.ready();
    detached.launcher.reset();
    const auto id = id_text(detached.options.id);
    Child status({cli, "status", id});
    check(status.wait() == 0, "public CLI STATUS");
    Child attach({cli, "attach", id});
    check(attach.wait() == 201, "public CLI attachment preserves application status");
    check(detached.child->wait() == 0, "fixture detached worker shutdown");
}

void actual_worker_refusal(const char* test) {
    Scratch scratch;
    const auto config = scratch.dir / "ssh_config";
    std::ofstream(config) << "Host *\nRemoteCommand echo conflicting\n";
    const auto options = launch(true);
    int pair[2];
    check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0, "make actual worker handoff");
    Fd launcher(pair[0]), inherited(pair[1]);
    Child worker({test, "--production-worker", config.string()}, inherited.get());
    inherited.reset();
    check(send_launch(launcher.get(), options, Clock::now() + 1s), "send real worker launch configuration");
    Connection endpoint(std::move(launcher), true);
    const auto result = receive(endpoint, Kind::StartupResult);
    check(matches_id(result.body, options.id) && result.body[16] == 1 && worker.wait() == 1,
          "production worker must surface effective SSH configuration failure");
    check(!fs::exists(scratch.dir / "xgshell"), "production failure must not publish a session");
}

void stats_samples() {
    using S = SessionStats;
    const auto id = *make_id();
    S now, previous, decoded;
    previous[S::Uptime] = 1000000;
    now[S::Uptime] = 3000000;
    now[S::Full] = 1;
    now[S::Region] = 3;
    now[S::Received] = 4000;
    now[S::Sent] = 100;
    now[S::Raw] = 8000;
    now[S::Encoded] = 3200;
    for (unsigned i = 1; i <= 1000000; ++i) now.times[S::Commit].add(i * 1us);
    auto packet = stats_reply(id, now);
    check(valid_message(packet, true) && !valid_message(packet, false) &&
          !read_stats(packet, *make_id(), decoded) && read_stats(packet, id, decoded), "stats identity and direction");
    packet.body.pop_back();
    check(!valid_message(packet, true) && !read_stats(packet, id, decoded), "truncated stats");
    std::ostringstream output;
    print_stats(output, id, decoded, &previous, true);
    const auto row = QJsonDocument::fromJson(QByteArray::fromStdString(output.str())).object();
    check(row["rx_protocol_B_s"] == 2000 && row["tx_protocol_B_s"] == 50 && row["updates_s"] == 2 &&
          row["raw_over_encoded"] == 2.5 && row["input_commit_ms"].isNull() &&
          row["heartbeat_rtt_ms"].toObject()["last"].isNull(), "JSON units and unavailable data");
    const auto time = row["qt_commit_ms"].toObject();
    check(time["total"] == 1000000 && time["n"] == 128 && time["last"] == 1000 &&
          time["p50"] == 999.936 && time["p95"] == 999.994 && time["max"] == 1000, "bounded timing ring");
    xgshell::protocol::ReservationPool pool(100);
    auto held = pool.reserve(80);
    held = {};
    check(pool.used() == 0 && pool.peak() == 80, "peak survives release");
}

void monitor_measurement() {
    using S = SessionStats;
    using M = MonitorStats;
    auto id = *make_id();
    M stats, decoded;
    stats[M::Damage] = 1;
    stats.codecs[2] = {7, 100, 125};
    auto packet = monitor_reply(id, stats);
    check(valid_message(packet, true) && !valid_message(packet, false) &&
          !read_monitor(packet, *make_id(), decoded) && read_monitor(packet, id, decoded) &&
          decoded[M::Damage] && decoded.codecs[2].encoded == 125, "bounded extended snapshot");
    packet.body += 'x';
    check(!valid_message(packet, true) && !read_monitor(packet, id, decoded), "no trailing fields");
    stats[M::Damage] = 2;
    check(!read_monitor(monitor_reply(id, stats), id, decoded), "invalid damage readback");
    Message set{Kind::SetDamageV1, id_body(id)};
    check(!valid_message(set, false), "boolean required");
    set.body += char(1);
    check(valid_message(set, false) && !valid_message(set, true), "damage set direction");
    set.body.back() = char(2);
    check(!valid_message(set, false), "canonical boolean required");
    set.body += char(0);
    check(!valid_message(set, false), "no trailing control bytes");

    Measurement m;
    m.session = id_text(id);
    m.id = "test";
    Reading r;
    r.valid = r.extended = true;
    r.stats = decoded;
    auto& s = r.stats.base;
    s[S::Uptime] = 500000;
    m.add(r);
    check(!m.rows.back().interval.rx, "first observation has no rate");
    s[S::Uptime] += 1250000;
    s[S::Received] = 1000;
    s[S::Raw] = 100;
    s[S::Encoded] = 125;
    for (int i = 0; i < 129; ++i) s.times[S::Commit].add(i * 1us);
    r.elapsed = 1.25;
    m.add(r);
    auto v = m.rows.back().interval;
    check(v.seconds == 1.25 && v.rx == 800 && v.reduction == -25 && v.ratio == .8 && v.lost_samples,
          "elapsed time, expansion and sample loss");
    r.elapsed += 1;
    s[S::Received] = 0;
    s[S::Uptime] += 1000000;
    m.add(r);
    check(m.rows.back().interval.reset && !m.rows.back().interval.rx, "counter reset");
    m.add({});
    m.add(r);
    check(m.rows.back().gap && !m.rows.back().interval.rx, "no bridging missing samples");
    r.elapsed += 5;
    s[S::Uptime] += 5000000;
    m.add(r);
    check(m.rows.back().gap && !m.rows.back().interval.seconds, "slow observer");
    for (int i = 0; i < 301; ++i) {
        ++r.elapsed;
        s[S::Uptime] += 1000000;
        m.add(r);
    }
    check(m.truncated && m.rows.size() == 300, "bounded rolling history");
    auto csv = export_csv(m);
    std::istringstream lines(csv);
    std::string line;
    std::getline(lines, line);
    const auto columns = std::count(line.begin(), line.end(), ',');
    check(line.starts_with("schema_version,utc,elapsed_s") && line.find("damage_transitions") != std::string::npos,
          "versioned CSV");
    std::set<std::string> unique;
    std::istringstream header(line);
    while (std::getline(header, line, ',')) check(unique.insert(line).second, "unique CSV fields");
    unsigned count = 0;
    while (std::getline(lines, line)) {
        check(std::count(line.begin(), line.end(), ',') == columns && line.find(m.session) != std::string::npos,
              "consistent CSV columns and session");
        ++count;
    }
    check(count == 300, "export retained samples only");
    m = {};
    check(m.rows.empty() && !m.truncated && s[S::Raw] == 100, "observer reset leaves worker alone");
}

void monitor_cli(const char* test, const char* cli) {
    Scratch scratch;
    Running run(test, false, "hold");
    run.ready();
    const auto& id = run.options.id;
    Directory directory;
    check(directory.open(false), "monitor lookup");
    auto legacy = request(directory, id, id, Kind::MonitorQueryV1);
    receive(legacy, Kind::Reject);
    auto stale = request(directory, id, *make_id(), Kind::StatsQuery);
    receive(stale, Kind::Reject);
    const auto path = scratch.dir / "sample";
    Fd log(::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600));
    Child monitor({cli, "stats", id_text(id), "--jsonl"}, -1, log.get());
    std::ifstream input(path);
    std::string line;
    for (const auto end = Clock::now() + 2s; Clock::now() < end && !std::getline(input, line);) {
        input.clear();
        std::this_thread::sleep_for(10ms);
    }
    const auto row = QJsonDocument::fromJson(QByteArray::fromStdString(line)).object();
    check(row["session"].toString().toStdString() == id_text(id) && row["full"] == 3 &&
          row["updates_s"].isNull(), "first live JSON line");
    check(::kill(monitor.child.pid, SIGINT) == 0 && monitor.wait() == 0, "interrupt only monitor");
    Child once({cli, "stats", id_text(id), "--once"});
    check(once.wait() == 0, "monitor can restart");
    auto query = request(directory, id, id, Kind::StatusQuery);
    check(attached_status(receive(query, Kind::Status), id), "monitor preserved original terminal");
    const auto first_size = fs::file_size(path);
    Child watching({cli, "stats", id_text(id), "--jsonl"}, -1, log.get());
    for (const auto end = Clock::now() + 2s; fs::file_size(path) == first_size && Clock::now() < end;)
        std::this_thread::sleep_for(10ms);
    check(fs::file_size(path) > first_size, "observer running during termination");
    terminate(*run.launcher, id);
    check(watching.wait() == 1, "monitor reports lost worker without claiming clean exit");
    check(run.child->wait() == 0, "monitored session cleanup");
    Child missing({cli, "stats", id_text(id), "--once"});
    check(missing.wait() == 1, "no stale statistics after worker exit");
}

void actual_cli_interrupt(const char* test, const char* cli) {
    Scratch scratch;
    Running detached(test, true, "hold");
    detached.ready();
    detached.launcher.reset();
    const auto& id = detached.options.id;
    Child cli_process({cli, "attach", id_text(id)});
    Directory directory;
    check(directory.open(false), "inspect CLI's attachment");
    bool attached = false;
    for (const auto deadline = Clock::now() + 2s; !attached && Clock::now() < deadline;) {
        auto query = request(directory, id, id, Kind::StatusQuery);
        attached = attached_status(receive(query, Kind::Status), id);
    }
    check(attached && ::kill(cli_process.child.pid, SIGINT) == 0, "interrupt the owned attached CLI");
    check(cli_process.wait() == 0 && detached.child->wait() == 0,
          "Ctrl+C should request STOP and wait for its typed cleanup outcome");
}

void filesystem_fences() {
    Scratch scratch;
    fs::create_symlink(scratch.dir, scratch.dir / "xgshell");
    Directory directory;
    check(!directory.open(true), "reject symlink at directory boundary");
    fs::remove(scratch.dir / "xgshell");
    check(directory.open(true), "open owner-only directory");
    const auto id = *make_id();
    const auto target = scratch.dir / "xgshell" / id_text(id);
    std::ofstream(target) << "keep";
    check(!directory.listen(id) && fs::is_regular_file(target), "publication cannot overwrite existing path");
    fs::remove(target);
    auto listener = directory.listen(id);
    check(static_cast<bool>(listener), "publish checked socket");
    bool truncated = false;
    fs::create_symlink(target, target.parent_path() / id_text(*make_id()));
    check(directory.candidates(truncated) == std::vector<SessionId>{id} && !truncated,
          "enumerate only canonical owner sockets without following symlinks");
    struct stat info{};
    check(::lstat(target.c_str(), &info) == 0 && S_ISSOCK(info.st_mode) && (info.st_mode & 0777) == 0600,
          "socket mode is 0600");
    check(::chmod(target.c_str(), 0666) == 0 && !directory.connect(id, Clock::now() + 1s),
          "client refuses an overly broad socket");
    check(directory.candidates(truncated).empty(), "exclude overly broad socket");
    fs::remove(target);
    std::ofstream(target) << "replacement";
    check(!directory.remove() && fs::is_regular_file(target), "cleanup must preserve replaced socket path");
}

void frame_bounds() {
    int pair[2];
    check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0, "IPC framing socket pair");
    Fd sender(pair[0]);
    Connection receiver(Fd(pair[1]), false);
    const auto id = *make_id();
    auto valid = encode({Kind::Attach, id_body(id)});
    check(valid.size() == 32 && valid.substr(0, 8) == std::string("XGIP\0\1\0\1", 8), "XGIP v1 envelope");
    for (const char ch : valid) {
        check(::send(sender.get(), &ch, 1, MSG_NOSIGNAL) == 1, "write split fixture octet");
    }
    const auto parsed = receive(receiver, Kind::Attach);
    check(matches_id(parsed.body, id), "fragmented identity remains exact");
    valid[14] = '\x40';
    check(::send(sender.get(), valid.data(), 16, MSG_NOSIGNAL) == 16, "send oversized header without body");
    Message rejected{};
    check(receiver.receive(rejected) == Progress::Invalid, "reject oversized IPC body at its header");
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--fixture") return fixture(argv[2]);
        if (argc == 3 && std::string_view(argv[1]) == "--production-worker") return worker_main(3, argv[2]);
        check(argc == 2, "client program required");
        stats_samples();
        monitor_measurement();
        monitor_cli(argv[0], argv[1]);
        frame_bounds();
        filesystem_fences();
        detach_and_attach(argv[0]);
        launcher_loss_and_attach_loss(argv[0]);
        startup_failure_and_cli(argv[0], argv[1]);
        actual_cli_interrupt(argv[0], argv[1]);
        actual_worker_refusal(argv[0]);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
