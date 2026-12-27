#include "xgshell/transport/ssh_channel.hpp"

#include "common/child_process.hpp"
#include "common/posix_utils.hpp"

#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <map>
#include <poll.h>
#include <pwd.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace xgshell::transport {
namespace {

using common::ChildStreams;
using common::OwnedProcess;
using common::ProcessKind;
using common::UniqueFd;
using common::adopt_above_stderr;
using common::child_exit;
using common::set_nonblocking;
using common::spawn_child;
using common::stop_child;

using Clock = std::chrono::steady_clock;
constexpr auto fixed_command = "/usr/libexec/xgshell-server --stdio-v1";
constexpr std::size_t max_config = 128 * 1024;
constexpr std::size_t max_diagnostics = 4096;

using Fd = UniqueFd;

bool alnum(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool name(std::string_view text) {
    return !text.empty() && (alnum(text.front()) || text.front() == '_') &&
        std::all_of(text.begin(), text.end(), [](char c) {
            return alnum(c) || c == '-' || c == '_' || c == '.';
        });
}

std::optional<std::string> destination_arg(std::string_view dest) {
    if (dest.empty() || dest.size() > 320) return {};
    const auto at = dest.find('@');
    const auto host = at == dest.npos ? dest : dest.substr(at + 1);
    if (at != dest.npos && !name(dest.substr(0, at))) return {};
    if (name(host) && host.size() <= 253) return std::string(dest);
    if (host.size() < 3 || host.front() != '[' || host.back() != ']') return {};
    const std::string address(host.substr(1, host.size() - 2));
    in6_addr parsed{};
    if (address.find('\0') != address.npos || ::inet_pton(AF_INET6, address.c_str(), &parsed) != 1) return {};
    // OpenSSH's plain destination syntax takes an unbracketed IPv6 address.
    return std::string(dest.substr(0, dest.size() - host.size())) + address;
}

std::vector<std::string> ssh_args(const std::string& dest, const std::string& config, bool inspect) {
    std::vector<std::string> args{"/usr/bin/ssh", "-T"};
    if (inspect) args.emplace_back("-G");
    if (!config.empty()) {
        args.emplace_back("-F");
        args.push_back(config);
    }
    for (const char* policy : {
            "BatchMode=yes", "Compression=no", "IPQoS=lowdelay",
            "ControlMaster=no", "ControlPath=none", "ControlPersist=no", "ClearAllForwardings=yes",
            "ForwardAgent=no", "ForwardX11=no", "ForwardX11Trusted=no", "Tunnel=no", "PermitLocalCommand=no",
            "EscapeChar=none", "EnableEscapeCommandline=no", "SessionType=default", "StdinNull=no",
            "ForkAfterAuthentication=no", "StrictHostKeyChecking=yes", "NoHostAuthenticationForLocalhost=no",
            "GSSAPIDelegateCredentials=no", "ServerAliveInterval=15", "ServerAliveCountMax=3"}) {
        args.emplace_back("-o");
        args.emplace_back(policy);
    }
    if (!inspect) {
        // lock proxy and command options on real ssh launch
        for (const char* lock : {
                "ProxyCommand=none", "ProxyJump=none", "KnownHostsCommand=none",
                "LocalCommand=none", "RemoteCommand=none", "ProxyUseFdpass=no",
                "VerifyHostKeyDNS=no", "IgnoreUnknown=GSSAPIKeyExchange", "GSSAPIKeyExchange=no"}) {
            args.emplace_back("-o");
            args.emplace_back(lock);
        }
    }
    args.insert(args.end(), {"--", dest, fixed_command});
    return args;
}

bool is_off(std::string_view value) {
    return value == "no" || value == "false";
}

bool is_on(std::string_view value) {
    return value == "yes" || value == "true";
}

bool known_hosts_file(std::string path) {
    if (path.compare(0, 2, "~/") == 0) {
        std::array<char, 16384> buffer{};
        passwd entry{}, *result = nullptr;
        if (::getpwuid_r(::getuid(), &entry, buffer.data(), buffer.size(), &result) != 0 ||
            !result || !entry.pw_dir) return false;
        path.replace(0, 1, entry.pw_dir);
    }
    struct stat info{};
    return !path.empty() && path.front() == '/' && ::stat(path.c_str(), &info) == 0 &&
           S_ISREG(info.st_mode) && ::access(path.c_str(), R_OK) == 0;
}

SshResult verify_config(std::string_view dump) {
    std::multimap<std::string, std::string> fields;
    std::istringstream lines{std::string(dump)};
    for (std::string line; std::getline(lines, line);) {
        const auto pos = line.find(' ');
        if (pos != line.npos) fields.emplace(line.substr(0, pos), line.substr(pos + 1));
    }
    const auto value = [&](const char* key) -> std::string_view {
        const auto it = fields.find(key);
        return it == fields.end() ? std::string_view{} : it->second;
    };
    const auto all_absent = [&](const char* key) {
        const auto [begin, end] = fields.equal_range(key);
        for (auto it = begin; it != end; ++it) {
            if (!it->second.empty() && it->second != "none") return false;
        }
        return true;
    };
    const auto all_off_or_absent = [&](const char* key) {
        const auto [begin, end] = fields.equal_range(key);
        for (auto it = begin; it != end; ++it) {
            if (!it->second.empty() && it->second != "none" && !is_off(it->second)) return false;
        }
        return true;
    };
    for (const char* key : {"requesttty", "compression", "controlmaster", "controlpersist",
                            "forwardagent", "forwardx11", "forwardx11trusted", "tunnel",
                            "permitlocalcommand", "enableescapecommandline", "stdinnull",
                            "forkafterauthentication", "nohostauthenticationforlocalhost"}) {
        if (!is_off(value(key))) return {SshStatus::Configuration, "required OpenSSH restriction missing"};
    }
    if (!is_on(value("batchmode")) || !is_on(value("clearallforwardings")) ||
        value("sessiontype") != "default" || value("escapechar") != "none" ||
        !all_absent("controlpath") || !all_absent("remotecommand") || !all_absent("localcommand") ||
        !all_absent("localforward") || !all_absent("remoteforward") || !all_absent("dynamicforward") ||
        !all_off_or_absent("proxyusefdpass") ||
        value("serveraliveinterval") != "15" || value("serveralivecountmax") != "3") {
        return {SshStatus::Configuration, "incompatible effective OpenSSH settings"};
    }
    if (!all_absent("proxycommand") || !all_absent("proxyjump")) {
        return {SshStatus::Route, "configured SSH proxy route requires separate verification"};
    }
    if (!is_on(value("stricthostkeychecking")) || !is_off(value("verifyhostkeydns")) ||
        !all_absent("knownhostscommand") ||
        !all_off_or_absent("gssapikeyexchange") ||
        !all_off_or_absent("gssapidelegatecredentials")) {
        return {SshStatus::Trust, "SSH trust or credential delegation setting requires review"};
    }
    for (const char* key : {"userknownhostsfile", "globalknownhostsfile"}) {
        const auto [begin, end] = fields.equal_range(key);
        for (auto it = begin; it != end; ++it) {
            std::istringstream paths{it->second};
            for (std::string path; paths >> path;) {
                if (known_hosts_file(std::move(path))) return {};
            }
        }
    }
    return {SshStatus::Trust, "configure a readable known-hosts file with a verified key or CA"};
}

}  // namespace

struct SshChannel::State {
    Fd protocol;
    Fd diagnostics;
    OwnedProcess child;
    std::string sanitized;
    bool write_open = true;

    State() { child.kind = ProcessKind::Ssh; child.label = "OpenSSH"; }

    SshResult start(const std::vector<std::string>& argv) {
        int sockets[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) < 0) {
            return {SshStatus::Io, "create SSH protocol socket pair"};
        }
        const int buf_bytes = 512 * 1024;
        for (int sfd : sockets) {
            (void)::setsockopt(sfd, SOL_SOCKET, SO_SNDBUF, &buf_bytes, sizeof(buf_bytes));
            (void)::setsockopt(sfd, SOL_SOCKET, SO_RCVBUF, &buf_bytes, sizeof(buf_bytes));
        }
        Fd child_io;
        const bool local_ok = adopt_above_stderr(protocol, sockets[0]);
        const bool child_ok = adopt_above_stderr(child_io, sockets[1]);
        int pipes[2];
        if (!local_ok || !child_ok || ::pipe2(pipes, O_CLOEXEC) < 0) {
            return {SshStatus::Io, "create SSH diagnostics pipe"};
        }
        Fd child_err;
        const bool err_read_ok = adopt_above_stderr(diagnostics, pipes[0]);
        const bool err_write_ok = adopt_above_stderr(child_err, pipes[1]);
        if (!err_read_ok || !err_write_ok || !set_nonblocking(protocol.get()) ||
            !set_nonblocking(diagnostics.get())) return {SshStatus::Io, "configure SSH descriptors"};
        const ChildStreams streams{child_io.get(), child_io.get(), child_err.get(), false};
        if (!spawn_child(child, argv, {{"SSH_ASKPASS_REQUIRE", "never"}},
                         -1, -1, nullptr, &streams)) return {SshStatus::Spawn, "start installed OpenSSH"};
        return {};
    }

    void drain_diagnostics() {
        while (diagnostics.get() >= 0) {
            char bytes[4096];
            const auto n = ::read(diagnostics.get(), bytes, sizeof(bytes));
            if (n == 0) {
                diagnostics.reset();
                return;
            }
            if (n < 0) {
                if (errno == EINTR) continue;
                return;
            }
            for (ssize_t i = 0; i < n && sanitized.size() < max_diagnostics; ++i) {
                const auto byte = static_cast<unsigned char>(bytes[i]);
                sanitized.push_back(byte >= 0x20 && byte <= 0x7e ? bytes[i] : ' ');
            }
        }
    }

    SshResult wait(short events, Deadline deadline) {
        for (;;) {
            const auto delay = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            if (delay.count() <= 0) return {SshStatus::Timeout, "SSH I/O deadline expired"};
            pollfd fds[] = {{protocol.get(), events, 0}, {diagnostics.get(), POLLIN, 0}};
            const auto count = ::poll(fds, 2, static_cast<int>(std::min<long long>(INT_MAX, delay.count())));
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 || (fds[0].revents & POLLNVAL)) return {SshStatus::Io, "poll SSH streams"};
            if (fds[1].revents) drain_diagnostics();
            if (fds[0].revents) return {};
        }
    }
};

SshChannel::SshChannel(std::unique_ptr<State> state) : state_(std::move(state)) {}
SshChannel::~SshChannel() { if (state_->child.pid > 0) stop(); }

bool valid_ssh_destination(std::string_view destination) { return destination_arg(destination).has_value(); }

std::unique_ptr<SshChannel> SshChannel::open(std::string_view destination, Deadline deadline,
                                             SshResult& result, const std::string& config,
                                             const std::function<bool()>& canceled, Command command) {
    const auto interrupted = [&] {
        if (!canceled || !canceled()) return false;
        result = {SshStatus::Canceled, "SSH startup canceled"};
        return true;
    };
    if (interrupted()) return {};
    const auto dest = destination_arg(destination);
    if (!dest) {
        result = {SshStatus::Destination, "invalid SSH destination"};
        return {};
    }
    if (config.find('\0') != config.npos) {
        result = {SshStatus::Configuration, "invalid local SSH config path"};
        return {};
    }
    {
        auto inspection = std::unique_ptr<SshChannel>(new SshChannel(std::make_unique<State>()));
        result = inspection->state_->start(ssh_args(*dest, config, true));
        if (result.status != SshStatus::Ok) return {};
        inspection->close_write();
        std::string dump, block;
        for (;;) {
            if (interrupted()) return {};
            const auto slice = canceled
                ? std::min(deadline, Clock::now() + std::chrono::milliseconds(20)) : deadline;
            result = inspection->read(block, slice);
            if (result.status == SshStatus::Timeout && Clock::now() < deadline) continue;
            if (result.status != SshStatus::Ok) break;
            if (block.size() > max_config - dump.size()) {
                result = {SshStatus::Configuration, "OpenSSH config inspection exceeded its byte limit"};
                return {};
            }
            dump.append(block);
        }
        if (result.status != SshStatus::Eof) return {};
        std::optional<int> status;
        while (Clock::now() < deadline) {
            if (interrupted()) return {};
            if (!child_exit(inspection->state_->child, status, nullptr)) {
                result = {SshStatus::Cleanup, "observe OpenSSH configuration process"};
                return {};
            }
            if (status) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!status) {
            result = {SshStatus::Timeout, "OpenSSH configuration deadline expired"};
            return {};
        }
        result = inspection->stop();
        if (result.status != SshStatus::Ok) return {};
        if (*status != 0) {
            result = {SshStatus::Configuration, "OpenSSH rejected configuration or found a conflicting RemoteCommand"};
            return {};
        }
        result = verify_config(dump);
        if (result.status != SshStatus::Ok) return {};
    }
    if (interrupted()) return {};
    if (Clock::now() >= deadline) {
        result = {SshStatus::Timeout, "OpenSSH startup deadline expired"};
        return {};
    }
    auto channel = std::unique_ptr<SshChannel>(new SshChannel(std::make_unique<State>()));
    auto args = ssh_args(*dest, config, false);
    if (command == Command::Check) {
        args.insert(args.begin()+1, {"-o", "PreferredAuthentications=publickey", "-o", "UpdateHostKeys=no"});
        args.back() = "if test -x /usr/libexec/xgshell-server; then echo XG_PRESENT; "
                      "exec /usr/libexec/xgshell-server --check-v1; else echo XG_MISSING; fi";
    }
    result = channel->state_->start(args);
    return result.status == SshStatus::Ok ? std::move(channel) : nullptr;
}

SshResult SshChannel::read(std::string& bytes, Deadline deadline) {
    bytes.clear();
    char buffer[65536];
    while (state_->protocol.get() >= 0) {
        const auto result = state_->wait(POLLIN, deadline);
        if (result.status != SshStatus::Ok) return result;
        const auto count = ::recv(state_->protocol.get(), buffer, sizeof(buffer), 0);
        if (count > 0) {
            bytes.assign(buffer, static_cast<std::size_t>(count));
            return {};
        }
        if (count == 0) return {SshStatus::Eof, "SSH protocol stream closed"};
        if (errno != EINTR && errno != EAGAIN) return {SshStatus::Io, "read SSH protocol stream"};
    }
    return {SshStatus::Eof, "SSH protocol stream closed"};
}

SshResult SshChannel::read_ready(std::string& bytes) {
    bytes.clear();
    char buffer[65536];
    std::size_t got = 0;
    const auto res = read_into(buffer, sizeof(buffer), got);
    if (res.status == SshStatus::Ok) bytes.assign(buffer, got);
    return res;
}

SshResult SshChannel::read_into(char* buffer, std::size_t capacity, std::size_t& received) {
    received = 0;
    if (state_->protocol.get() < 0) return {SshStatus::Eof, "SSH protocol stream closed"};
    if (state_->diagnostics.get() >= 0) state_->drain_diagnostics();
    if (!buffer || capacity == 0) return {SshStatus::Io, "invalid SSH read buffer"};
    const auto count = ::recv(state_->protocol.get(), buffer, capacity, 0);
    if (count > 0) {
        received = static_cast<std::size_t>(count);
        return {};
    }
    if (count == 0) return {SshStatus::Eof, "SSH protocol stream closed"};
    if (errno == EINTR || errno == EAGAIN) return {SshStatus::WouldBlock, ""};
    return {SshStatus::Io, "read SSH protocol stream"};
}

SshResult SshChannel::write_ready(std::string_view bytes, std::size_t& written) {
    written = 0;
    if (state_->protocol.get() < 0 || !state_->write_open) return {SshStatus::Eof, "SSH protocol input closed"};
    if (bytes.empty()) return {};
    const auto count = ::send(state_->protocol.get(), bytes.data(), bytes.size(), MSG_NOSIGNAL);
    if (count > 0) {
        written = static_cast<std::size_t>(count);
        return {};
    }
    if (count < 0 && (errno == EINTR || errno == EAGAIN)) return {SshStatus::WouldBlock, ""};
    close_write();
    return {SshStatus::Io, "write SSH protocol stream"};
}

SshResult SshChannel::write_batch_ready(const std::string_view* parts, std::size_t count, std::size_t& written) {
    written = 0;
    if (state_->protocol.get() < 0 || !state_->write_open) return {SshStatus::Eof, "SSH protocol input closed"};
    if (!parts || count == 0) return {};
    if (count == 1) return write_ready(parts[0], written);
    std::array<iovec, 8> iov{};
    const std::size_t n = std::min(count, iov.size());
    for (std::size_t i = 0; i < n; ++i) {
        iov[i].iov_base = const_cast<char*>(parts[i].data());
        iov[i].iov_len = parts[i].size();
    }
    msghdr msg{};
    msg.msg_iov = iov.data();
    msg.msg_iovlen = n;
    const auto sent = ::sendmsg(state_->protocol.get(), &msg, MSG_NOSIGNAL);
    if (sent > 0) {
        written = static_cast<std::size_t>(sent);
        return {};
    }
    if (sent < 0 && (errno == EINTR || errno == EAGAIN)) return {SshStatus::WouldBlock, ""};
    close_write();
    return {SshStatus::Io, "write SSH protocol stream"};
}

SshResult SshChannel::write(std::string_view bytes, Deadline deadline) {
    if (state_->protocol.get() < 0 || !state_->write_open) return {SshStatus::Eof, "SSH protocol input closed"};
    while (!bytes.empty()) {
        const auto result = state_->wait(POLLOUT, deadline);
        if (result.status != SshStatus::Ok) {
            close_write();
            return result;
        }
        const auto count = ::send(state_->protocol.get(), bytes.data(), bytes.size(), MSG_NOSIGNAL);
        if (count > 0) bytes.remove_prefix(static_cast<std::size_t>(count));
        else if (count == 0 || (errno != EINTR && errno != EAGAIN)) {
            close_write();
            return {SshStatus::Io, "write SSH protocol stream"};
        }
    }
    return {};
}

SshResult SshChannel::close_write() {
    if (!std::exchange(state_->write_open, false)) return {};
    return ::shutdown(state_->protocol.get(), SHUT_WR) == 0
        ? SshResult{} : SshResult{SshStatus::Io, "close SSH protocol input"};
}

SshResult SshChannel::stop() {
    state_->protocol.reset();
    state_->diagnostics.reset();
    if (state_->child.pid <= 0) return {};
    if (stop_child(state_->child, 250, 500)) return {SshStatus::Cleanup, "could not stop owned OpenSSH child"};
    return {};
}

int SshChannel::protocol_fd() const noexcept { return state_->protocol.get(); }
int SshChannel::diagnostics_fd() const noexcept { return state_->diagnostics.get(); }
std::string SshChannel::take_diagnostics() { return std::exchange(state_->sanitized, {}); }

}  // namespace xgshell::transport
