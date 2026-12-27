#include "client/local_ipc.hpp"
#include "client/session_stats.hpp"

#include "protocol/bytes.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <dirent.h>
#include <filesystem>
#include <poll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace xgshell::client {
namespace {

using common::fill_random;
using common::hex_encode;
using common::is_private_dir;
using common::mode_is;
using common::open_private_runtime_dir;
using common::trusted_peer_uid;
using protocol::append;
using protocol::Reader;
using transport::valid_ssh_destination;
constexpr std::size_t header = 16;
constexpr std::size_t payload_limit = 8192;
constexpr std::size_t buffered_limit = (header + payload_limit) * 2;
constexpr std::size_t launch_limit = 132000;

bool text(Reader& reader) {
    return protocol::valid_wire_text(reader.counted());
}

int hex_digit(char byte) {
    if (byte >= '0' && byte <= '9') return byte - '0';
    if (byte >= 'a' && byte <= 'f') return byte - 'a' + 10;
    return -1;
}

sockaddr_un address(const std::string& path) {
    sockaddr_un result{};
    result.sun_family = AF_UNIX;
    if (path.size() < sizeof(result.sun_path)) std::memcpy(result.sun_path, path.c_str(), path.size() + 1);
    return result;
}

bool transfer_exact(int fd, char* input, std::string_view output, std::size_t length, Deadline until) {
    std::size_t done = 0;
    while (done < length && wait_fd(fd, input ? POLLIN : POLLOUT, until)) {
        const auto count = input ? ::recv(fd, input + done, length - done, MSG_DONTWAIT)
                                 : ::send(fd, output.data() + done, length - done, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (count > 0) done += static_cast<std::size_t>(count);
        else if (count == 0 || (errno != EINTR && errno != EAGAIN)) return false;
    }
    return done == length;
}

}  // namespace

std::optional<SessionId> make_id() {
    SessionId result{};
    if (!fill_random(result)) return {};
    return result;
}
std::optional<SessionId> parse_id(std::string_view text) {
    SessionId id{};
    if (text.size() != id.size() * 2) return {};
    for (std::size_t i = 0; i < id.size(); ++i) {
        const int hi = hex_digit(text[2*i]), lo = hex_digit(text[2*i+1]);
        if (hi < 0 || lo < 0) return {};
        id[i] = static_cast<unsigned char>((hi << 4) | lo);
    }
    return id;
}
std::string id_text(const SessionId& session) {
    return hex_encode(session);
}
std::string id_body(const SessionId& session) {
    return {reinterpret_cast<const char*>(session.data()), session.size()};
}
bool matches_id(std::string_view body, const SessionId& id) {
    return body.size() >= id.size() && std::memcmp(body.data(), id.data(), id.size()) == 0;
}
bool trusted_peer(int fd, uid_t owner) {
    return trusted_peer_uid(fd, owner);
}

bool valid_message(const Message& message, bool from_worker) {
    if (message.body.size() > payload_limit) return false;
    Reader reader(message.body);
    switch (message.kind) {
    case Kind::Attach:
    case Kind::StatusQuery:
    case Kind::StatsQuery:
    case Kind::Accept:
        return from_worker == (message.kind == Kind::Accept) && message.body.size() == 16;
    case Kind::Terminate:
        if (from_worker) return false;
        reader.take(16);
        if (const auto reason = reader.u16(); reason < 1 || reason > 4) return false;
        break;
    case Kind::Reject:
        if (!from_worker) return false;
        if (const auto reason = reader.u16(); reason < 1 || reason > 5) return false;
        if (!text(reader)) return false;
        break;
    case Kind::StartupResult: {
        if (!from_worker) return false;
        reader.take(16);
        const auto result = reader.u8();
        const auto reason = reader.u16();
        if (result > 1 || (result == 0 ? reason != 0 : reason < 1 || reason > 13) || !text(reader)) return false;
        break;
    }
    case Kind::Status: {
        if (!from_worker) return false;
        reader.take(16);
        const auto stage = reader.u16();
        if (stage < 1 || stage > 7 || reader.u8() > 1) return false;
        break;
    }
    case Kind::SessionEnded: {
        if (!from_worker) return false;
        reader.take(16);
        reader.u64(); // Correlation with the remote STOP, if one was sent.
        const auto outcome = reader.u16();
        const auto result = reader.i32();
        if (outcome < 1 || outcome > 3 || (outcome == 1 ? result < -64 || result > 255 : result != 0) ||
            reader.u8() > 1 || reader.u8() != 0) return false;
        break;
    }
    case Kind::MonitorQueryV1:
        return !from_worker && message.body.size() == 16;
    case Kind::SetDamageV1:
    case Kind::DamageV1:
        return from_worker == (message.kind == Kind::DamageV1) && message.body.size() == 17 &&
               static_cast<unsigned char>(message.body.back()) <= 1;
    case Kind::MonitorV1:
        return from_worker && message.body.size() == monitor_body_size;
    case Kind::Stats:
        return from_worker && message.body.size() == stats_body_size;
    case Kind::Diagnostic:
        if (!from_worker) return false;
        if (const auto category = reader.u8(); category < 1 || category > 3) return false;
        if (!text(reader)) return false;
        break;
    default:
        return false;
    }
    return reader.done();
}

std::string encode(const Message& message) {
    std::string frame("XGIP");
    append(frame, std::uint16_t{1});
    append(frame, static_cast<std::uint16_t>(message.kind));
    append(frame, std::uint32_t{0});
    append(frame, static_cast<std::uint32_t>(message.body.size()));
    frame.append(message.body);
    return frame;
}

bool Connection::send(const Message& message) {
    if (!valid_message(message, !read_worker_) || header + message.body.size() > buffered_limit - output_.size()) {
        return false;
    }
    output_.append(encode(message));
    return true;
}

Progress Connection::flush() {
    if (output_.empty()) return Progress::Ready;
    const auto n = ::send(fd(), output_.data() + written_, output_.size() - written_, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n < 0) return errno == EINTR || errno == EAGAIN ? Progress::Wait : Progress::Closed;
    if (n == 0) return Progress::Closed;
    written_ += static_cast<std::size_t>(n);
    if (written_ == output_.size()) {
        output_.clear();
        written_ = 0;
        return Progress::Ready;
    }
    return Progress::Wait;
}

Progress Connection::receive(Message& message) {
    // Parse one bounded frame at a time while leaving later frames buffered until read.
    const auto parse = [&] {
        if (input_.size() < header) return Progress::Wait;
        Reader fields(std::string_view(input_).substr(0, header));
        if (fields.take(4) != "XGIP" || fields.u16() != 1) return Progress::Invalid;
        const auto kind = static_cast<Kind>(fields.u16());
        if (fields.u32() != 0) return Progress::Invalid;
        const auto size = fields.u32();
        if (size > payload_limit) return Progress::Invalid;
        if (input_.size() < header + size) return Progress::Wait;
        message = {kind, input_.substr(header, size)};
        input_.erase(0, header + size);
        return valid_message(message, read_worker_) ? Progress::Ready : Progress::Invalid;
    };
    if (const auto ready = parse(); ready != Progress::Wait) return ready;
    char block[4096];
    const auto n = ::recv(fd(), block, sizeof(block), MSG_DONTWAIT);
    if (n < 0) return errno == EINTR || errno == EAGAIN ? Progress::Wait : Progress::Closed;
    if (n == 0) return input_.empty() ? Progress::Closed : Progress::Invalid;
    if (static_cast<std::size_t>(n) > buffered_limit - input_.size()) return Progress::Invalid;
    input_.append(block, static_cast<std::size_t>(n));
    return parse();
}

bool Directory::open(bool create) {
    directory_ = open_private_runtime_dir("xgshell", "xgshell-", create);
    return static_cast<bool>(directory_);
}

std::string Directory::socket_path(const std::string& name) const {
    // Pin path through the open directory fd so ancestor renames cannot redirect it.
    return "/proc/self/fd/" + std::to_string(directory_.get()) + "/" + name;
}

bool Directory::private_socket(const std::string& name) const {
    struct stat info{};
    return is_private_dir(directory_.get()) && ::fstatat(directory_.get(), name.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0 &&
           S_ISSOCK(info.st_mode) && mode_is(info, 0600);
}

std::vector<SessionId> Directory::candidates(bool& truncated) const {
    std::vector<SessionId> ids;
    truncated = false;
    if (!is_private_dir(directory_.get())) return ids;
    const int fd = ::openat(directory_.get(), ".", O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) return ids;
    auto close_dir = [](DIR* d) { ::closedir(d); };
    std::unique_ptr<DIR, decltype(close_dir)> dir(::fdopendir(fd), close_dir);
    if (!dir) { ::close(fd); return ids; }
    unsigned scanned = 0;
    while (auto* entry = ::readdir(dir.get())) {
        if (++scanned > 256 || ids.size() >= 32) { truncated = true; break; }
        const auto id = parse_id(entry->d_name);
        if (id && id_text(*id) == entry->d_name && private_socket(entry->d_name)) ids.push_back(*id);
    }
    return ids;
}

Fd Directory::connect(const SessionId& id, Deadline until) const {
    const auto name = id_text(id);
    if (!private_socket(name)) return Fd();
    const auto target = address(socket_path(name));
    Fd fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (!fd || !target.sun_path[0]) return Fd();
    for (;;) {
        if (::connect(fd.get(), reinterpret_cast<const sockaddr*>(&target), sizeof(target)) == 0) break;
        if (errno == EINTR && Clock::now() < until) continue;
        if (errno != EINPROGRESS || !wait_fd(fd.get(), POLLOUT, until)) return Fd();
        int error = 0;
        socklen_t size = sizeof(error);
        if (::getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &error, &size) != 0 || error != 0) return Fd();
        break;
    }
    if (!private_socket(name) || !trusted_peer(fd.get(), ::geteuid())) return Fd();
    return fd;
}

Fd Directory::accept(int listener) const {
    Fd fd(::accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
    struct stat current{}, original{};
    if (!fd || !private_socket(owned_name_) || ::fstat(inode_.get(), &original) != 0 ||
        ::fstatat(directory_.get(), owned_name_.c_str(), &current, AT_SYMLINK_NOFOLLOW) != 0 ||
        current.st_ino != original.st_ino || current.st_dev != original.st_dev ||
        !trusted_peer(fd.get(), ::geteuid())) return Fd();
    return fd;
}

Fd Directory::listen(const SessionId& id) {
    if (!is_private_dir(directory_.get()) || !owned_name_.empty()) return Fd();
    const auto name = id_text(id);
    const auto target = address(socket_path(name));
    Fd fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (!fd || !target.sun_path[0] ||
        ::bind(fd.get(), reinterpret_cast<const sockaddr*>(&target), sizeof(target)) != 0) return Fd();
    inode_ = Fd(::openat(directory_.get(), name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    struct stat info{};
    if (!inode_ || ::fstat(inode_.get(), &info) != 0 || !S_ISSOCK(info.st_mode) ||
        info.st_uid != ::geteuid()) return Fd();
    owned_name_ = name;
    const auto pinned_socket = "/proc/self/fd/" + std::to_string(inode_.get());
    if (::chmod(pinned_socket.c_str(), 0600) != 0 || !private_socket(name) || ::listen(fd.get(), 8) != 0) {
        remove();
        return Fd();
    }
    return fd;
}

bool Directory::remove() {
    if (owned_name_.empty()) return true;
    struct stat current{}, original{};
    if (::fstatat(directory_.get(), owned_name_.c_str(), &current, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno != ENOENT) return false;
    } else if (::fstat(inode_.get(), &original) != 0 || current.st_ino != original.st_ino ||
               current.st_dev != original.st_dev ||
               ::unlinkat(directory_.get(), owned_name_.c_str(), 0) != 0) {
        return false;
    }
    owned_name_.clear();
    inode_.reset();
    return true;
}
Directory::~Directory() { remove(); }

bool wait_fd(int fd, short events, Deadline until) {
    while (Clock::now() < until) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now()).count();
        pollfd watch{fd, events, 0};
        const auto n = ::poll(&watch, 1, static_cast<int>(std::min<long long>(INT_MAX, remaining)));
        if (n > 0) return !(watch.revents & POLLNVAL);
        if (n < 0 && errno != EINTR) return false;
    }
    return false;
}
bool flush_until(Connection& connection, Deadline until) {
    while (connection.pending() && wait_fd(connection.fd(), POLLOUT, until)) {
        if (connection.flush() == Progress::Closed) return false;
    }
    return !connection.pending();
}
bool receive_until(Connection& connection, Message& result, Deadline until) {
    while (Clock::now() < until) {
        const auto progress = connection.receive(result);
        if (progress == Progress::Ready) return true;
        if (progress != Progress::Wait || !wait_fd(connection.fd(), POLLIN, until)) break;
    }
    return false;
}

bool send_launch(int fd, const LaunchOptions& options, Deadline until) {
    const auto payload = protocol::payload_for(options.request);
    if (payload.empty() || !valid_ssh_destination(options.destination) ||
        options.timing.first_content < std::chrono::seconds(1) ||
        options.timing.first_content > std::chrono::hours(24) ||
        static_cast<std::uint8_t>(options.audio) > 2 ||
        static_cast<std::uint8_t>(options.quality) > 2 ||
        options.renderer > 2 || options.scale_mode > 1 || options.reconnect_timeout > 3600 ||
        payload.size() + options.destination.size() + 30 > launch_limit) return false;
    std::string bytes("XGL1");
    append(bytes, static_cast<std::uint32_t>(payload.size() + options.destination.size() + 30));
    bytes.append(id_body(options.id));
    // Local launch flags never enter the remote LaunchRequest.
    const std::uint8_t flags = static_cast<std::uint8_t>(
        (options.detach ? 1 : 0) | (options.show_damage ? 2 : 0) |
        (options.mic ? 4 : 0) | (options.no_tray ? 8 : 0) |
        (options.custom_geometry ? 16 : 0) | (options.show_hud ? 32 : 0));
    append(bytes, flags);
    append(bytes, static_cast<std::uint8_t>(options.timing.wait_forever));
    append(bytes, static_cast<std::uint32_t>(options.timing.first_content.count()));
    append(bytes, static_cast<std::uint8_t>(options.audio));
    append(bytes, static_cast<std::uint8_t>(options.quality));
    append(bytes, options.renderer);
    append(bytes, options.scale_mode);
    append(bytes, options.reconnect_timeout);
    append(bytes, static_cast<std::uint16_t>(options.destination.size()));
    bytes.append(options.destination);
    bytes.append(payload);
    return transfer_exact(fd, nullptr, bytes, bytes.size(), until);
}

bool receive_launch(int fd, LaunchOptions& options, Deadline until) {
    std::array<char, 8> envelope{};
    if (!transfer_exact(fd, envelope.data(), {}, envelope.size(), until)) return false;
    Reader header_reader({envelope.data(), envelope.size()});
    if (header_reader.take(4) != "XGL1") return false;
    const auto size = header_reader.u32();
    if (size < 31 || size > launch_limit) return false;
    std::string payload(size, '\0');
    if (!transfer_exact(fd, payload.data(), {}, size, until)) return false;
    Reader reader(payload);
    const auto id = reader.take(16);
    if (id.size() != options.id.size()) return false;
    std::memcpy(options.id.data(), id.data(), options.id.size());
    const auto flags = reader.u8(), wait = reader.u8();
    const auto first = reader.u32();
    const auto audio = reader.u8(), quality = reader.u8(), renderer = reader.u8(), scale_mode = reader.u8();
    const auto reconnect_timeout = reader.u16();
    const auto destination = reader.counted();
    if (flags > 63 || wait > 1 || first < 1000 || first > 86400000 ||
        audio > 2 || quality > 2 || renderer > 2 || scale_mode > 1 || reconnect_timeout > 3600 ||
        destination.empty() || !valid_ssh_destination(destination) || 30 + destination.size() > size) return false;
    if (protocol::parse_launch(std::string_view(payload).substr(30 + destination.size()), protocol::reference_profile,
                               options.request) != protocol::WireError::None) return false;
    options.detach = (flags & 1) != 0;
    options.show_damage = (flags & 2) != 0;
    options.mic = (flags & 4) != 0;
    options.no_tray = (flags & 8) != 0;
    options.custom_geometry = (flags & 16) != 0;
    options.show_hud = (flags & 32) != 0;
    options.audio = static_cast<AudioMode>(audio);
    options.quality = static_cast<QualityMode>(quality);
    options.renderer = renderer;
    options.scale_mode = scale_mode;
    options.reconnect_timeout = reconnect_timeout;
    options.timing.wait_forever = wait != 0;
    options.timing.first_content = std::chrono::milliseconds(first);
    options.destination = destination;
    return true;
}

}  // namespace xgshell::client
