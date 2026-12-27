#include "client/monitor.hpp"
#include <algorithm>
#include "common/diagnostics.hpp"

#include <QLibraryInfo>
#include <iomanip>
#include <iostream>
#include <unistd.h>

namespace xgshell::client {
using namespace std::chrono_literals;
using namespace transport;

SessionList discover_sessions() {
    Directory directory;
    SessionList result;
    const auto end = Clock::now() + 1200ms;
    if (!directory.open(false)) {
        result.unavailable = errno != ENOENT;
        return result;
    }
    for (const auto& id : directory.candidates(result.limited)) {
        if (Clock::now() >= end) { result.limited = true; break; }
        const auto due = std::min(end, Clock::now() + 180ms);
        auto fd = directory.connect(id, due);
        if (!fd) continue;
        Connection connection(std::move(fd), true);
        Message reply{};
        if (connection.send({Kind::StatusQuery, id_body(id)}) && flush_until(connection, due) &&
            receive_until(connection, reply, due) && !connection.buffered() &&
            reply.kind == Kind::Status && matches_id(reply.body, id))
            result.ids.push_back(id);
    }
    return result;
}

int list_sessions() {
    const auto found = discover_sessions();
    if (found.unavailable) {
        std::cerr << "Cannot inspect the private session directory. Check runtime directory permissions.\n";
        return 1;
    }
    for (const auto& id : found.ids) std::cout << id_text(id) << "  responding\n";
    if (found.ids.empty()) std::cout << "No responding sessions.\n";
    if (found.limited) std::cerr << "Session scan limited. Check individual IDs with xgshell status.\n";
    return found.limited ? 1 : 0;
}

namespace {
void row(const char* status, const char* name, std::string_view detail) {
    std::cout << std::left << std::setw(9) << status << std::setw(24) << name << detail << std::endl;
}

void audio_rows(bool local, bool libraries, bool service) {
    row(libraries ? "OK" : "WARN", local ? "Client audio libraries" : "Server audio libraries",
        libraries ? "Pulse and Opus loaded" : "Install Pulse and Opus runtime libraries for sound");
    row(service ? "OK" : "WARN", local ? "Client audio socket" : "Server audio socket",
        service ? "User socket reachable, playback untested" : "Check the user audio service for sound");
}

int failure(const char* name, const char* detail) {
    row("FAIL", name, detail);
    return 1;
}
} // namespace

int check_destination(std::string_view dest, const std::function<bool()>& canceled) {
    row("OK", "Client", "XGshell " XGSHELL_BUILD);
    const auto plugins = QLibraryInfo::path(QLibraryInfo::PluginsPath) + "/platforms/";
    const bool wayland = !qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY");
    const bool display = wayland || !qEnvironmentVariableIsEmpty("DISPLAY");
    const auto platform = qEnvironmentVariable("QT_QPA_PLATFORM").section(':', 0, 0);
    const auto plugin = [&](const char* name) {
        return access((plugins + "libq" + name + ".so").toLocal8Bit().constData(), R_OK) == 0;
    };
    const bool qpa = ((platform.isEmpty() || platform == "xcb") && plugin("xcb") &&
                      !qEnvironmentVariableIsEmpty("DISPLAY")) ||
                     ((platform.isEmpty() || platform == "wayland") && wayland &&
                      (plugin("wayland-generic") || plugin("wayland")));
    row(display ? "OK" : "FAIL", "Desktop environment",
        display ? "Display variable set, GUI startup untested" : "Run from a graphical desktop");
    row(qpa ? "OK" : "FAIL", "Qt platform file",
        qpa ? "Matching plugin present" : "Check display and install matching Qt xcb or Wayland plugin");
    audio_rows(true, common::audio_libraries(), common::audio_socket());
    if (access("/usr/bin/ssh", X_OK)) return failure("OpenSSH", "Install the OpenSSH client");
    row("OK", "OpenSSH", "/usr/bin/ssh");
    SshResult result;
    const auto end = Clock::now() + 12s;
    auto channel = SshChannel::open(dest, end, result, {}, canceled, SshChannel::Command::Check);
    if (!channel) return failure("SSH setup", result.detail);
    row("OK", "SSH configuration", "Effective settings accepted");
    channel->close_write();
    std::string reply, block;
    for (;;) {
        if (canceled()) return failure("SSH", "Interrupted. Retry when ready");
        if (Clock::now() >= end) return failure("SSH timeout", "Check route, SSH service and port");
        auto state = channel->read(block, std::min(end, Clock::now()+100ms));
        if (state.status == SshStatus::Timeout) continue;
        if (state.status == SshStatus::Eof) break;
        if (state.status != SshStatus::Ok || reply.size()+block.size() > 1024)
            return failure("SSH response", "Check server and shell startup output");
        reply += block;
    }
    if (!reply.starts_with("XG_PRESENT\n") && reply != "XG_MISSING\n") {
        const auto log = channel->take_diagnostics();
        if (log.find("Host key verification failed") != std::string::npos || log.find("HOST IDENTIFICATION HAS CHANGED") != std::string::npos)
            return failure("SSH trust", "Verify the server fingerprint out of band");
        if (log.find("Permission denied") != std::string::npos)
            return failure("SSH authentication", "Check your user, public key and ssh-agent");
        if (log.find("Could not resolve") != std::string::npos || log.find("Connection refused") != std::string::npos || log.find("No route") != std::string::npos)
            return failure("SSH connection", "Check hostname, SSH service, port and route");
        return failure("SSH or remote command", "Test strict batch SSH and check shell startup output");
    }
    row("OK", "SSH trust and login", "Strict host check and public-key authentication");
    if (reply == "XG_MISSING\n") return failure("Server", "Install executable /usr/libexec/xgshell-server");
    std::string_view data(reply);
    if (!data.starts_with("XG_PRESENT\nXG1 ")) {
        row("UNKNOWN", "Server protocol", "Probe unsupported or failed. Check server version and upgrade");
        return 1;
    }
    data.remove_prefix(std::string_view("XG_PRESENT\nXG1 ").size());
    auto space = data.find(' ');
    if (!space || space > 80 || data.substr(0, space).find_first_not_of("0123456789abcdef.+-rcunknown") != data.npos ||
        data.size() < space+8 || data[space+7] != '\n')
        return failure("Server response", "Check server package format");
    auto flags = data.substr(space+1,6);
    if (flags.find_first_not_of("01") != flags.npos) return failure("Server response", "Check server flags");
    row("OK", "Server", data.substr(0, space));
    bool ok = qpa && display;
    const char* tools[] = {"Xvfb", "Openbox", "xauth"};
    for (unsigned i=0; i<3; ++i) {
        const bool found = flags[i]=='1';
        row(found ? "OK" : "FAIL", tools[i], found ? "Executable present" : "Install server dependencies");
        ok &= found;
    }
    audio_rows(false, flags[3]=='1', flags[4]=='1');
    using namespace protocol;
    SessionCodec codec(Role::Client, common::graphics_hello());
    std::string selection, expected;
    SessionCodec size_probe(Role::Server, common::graphics_hello());
    if (size_probe.send_hello(expected) != WireError::None || data.size()-space-8 != expected.size() ||
        codec.receive(data.substr(space+8)) != WireError::None || codec.send_selection(selection) != WireError::None ||
        !codec.selection()) return failure("Protocol", "Incompatible server greeting. Install matching packages");
    row("OK", "Protocol", "Server Hello and local selection compatible, application launch untested");
    constexpr auto required = lz4_capability | zstd_capability | zstd_delta_capability;
    if ((codec.selection()->enabled & required) != required || flags[5]!='1' || !jpeg_available())
        return failure("Codecs", "Install full builds with LZ4, Zstd and JPEG");
    row("OK", "Codecs", "LZ4, Zstd, delta and optional JPEG available");
    return ok ? 0 : 1;
}
} // namespace xgshell::client
