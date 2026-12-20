#include "s01/session_resume.hpp"

#include "protocol/bytes.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace xgshell::s01 {
namespace {

constexpr char hex_digits[] = "0123456789abcdef";

std::string hex_id(const std::array<std::uint8_t, 16>& id) {
    std::string out;
    out.reserve(32);
    for (std::uint8_t b : id) {
        out.push_back(hex_digits[b >> 4]);
        out.push_back(hex_digits[b & 15]);
    }
    return out;
}

bool mode_is(const struct stat& st, mode_t mode) noexcept {
    return (st.st_mode & 07777) == mode && st.st_uid == ::geteuid();
}

bool private_dir(int fd) noexcept {
    struct stat st{};
    return fd >= 0 && ::fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) && mode_is(st, 0700);
}

bool trusted_peer_uid(int fd) noexcept {
    ucred cred{};
    socklen_t len = sizeof(cred);
    return ::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 &&
           len == sizeof(cred) && cred.uid == ::geteuid();
}

UniqueFd open_resume_dir(bool create) {
    const auto* runtime = std::getenv("XDG_RUNTIME_DIR");
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    const std::filesystem::path root = (runtime && *runtime) ? runtime : "/tmp";
    if (!root.is_absolute() || root != root.lexically_normal()) return {};
    UniqueFd parent(::open(root.c_str(), flags));
    if (!parent) return {};
    struct stat st{};
    if (runtime && *runtime) {
        if (!private_dir(parent.get())) return {};
    } else if (::fstat(parent.get(), &st) != 0 || st.st_uid != 0 || !(st.st_mode & S_ISVTX)) {
        return {};
    }
    const std::string leaf = (runtime && *runtime)
        ? "xgshell-resume" : ("xgshell-resume-" + std::to_string(::geteuid()));
    if (create && ::mkdirat(parent.get(), leaf.c_str(), 0700) != 0 && errno != EEXIST) return {};
    UniqueFd dir(::openat(parent.get(), leaf.c_str(), flags));
    if (!private_dir(dir.get())) return {};
    return dir;
}

std::string pinned_path(int dir_fd, const std::string& name) {
    return "/proc/self/fd/" + std::to_string(dir_fd) + "/" + name;
}

sockaddr_un make_addr(const std::string& path) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() < sizeof(addr.sun_path)) {
        std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    }
    return addr;
}

bool verify_private_socket(int dir_fd, const std::string& name) noexcept {
    struct stat st{};
    return private_dir(dir_fd) &&
           ::fstatat(dir_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 &&
           S_ISSOCK(st.st_mode) && mode_is(st, 0600);
}

}  // namespace

bool constant_time_equal(const std::array<std::uint8_t, 32>& a,
                         const std::array<std::uint8_t, 32>& b) noexcept {
    volatile std::uint8_t diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff = static_cast<std::uint8_t>(diff | static_cast<std::uint8_t>(a[i] ^ b[i]));
    }
    return diff == 0;
}

ResumeListener::~ResumeListener() { close(); }

bool ResumeListener::open(std::uint32_t keep_alive_seconds) {
    close();
    if (keep_alive_seconds == 0 || keep_alive_seconds > 3600) return false;
    if (!fill_random(token_.id) || !fill_random(token_.secret)) return false;
    token_.keep_alive_seconds = keep_alive_seconds;

    dir_ = open_resume_dir(true);
    if (!dir_) return false;
    name_ = hex_id(token_.id) + ".sock";
    const auto path = pinned_path(dir_.get(), name_);
    const auto addr = make_addr(path);
    if (!addr.sun_path[0]) {
        close();
        return false;
    }
    UniqueFd fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (!fd || ::bind(fd.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        close();
        return false;
    }
    inode_ = UniqueFd(::openat(dir_.get(), name_.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    struct stat st{};
    if (!inode_ || ::fstat(inode_.get(), &st) != 0 || !S_ISSOCK(st.st_mode) || st.st_uid != ::geteuid()) {
        close();
        return false;
    }
    const auto pin = "/proc/self/fd/" + std::to_string(inode_.get());
    if (::chmod(pin.c_str(), 0600) != 0 || !verify_private_socket(dir_.get(), name_) ||
        ::listen(fd.get(), 4) != 0) {
        close();
        return false;
    }
    sock_ = std::move(fd);
    failed_attempts_ = 0;
    return true;
}

bool ResumeListener::verify_socket_inode() const {
    if (!dir_ || !inode_ || name_.empty()) return false;
    struct stat cur{}, orig{};
    return verify_private_socket(dir_.get(), name_) &&
           ::fstat(inode_.get(), &orig) == 0 &&
           ::fstatat(dir_.get(), name_.c_str(), &cur, AT_SYMLINK_NOFOLLOW) == 0 &&
           cur.st_ino == orig.st_ino && cur.st_dev == orig.st_dev;
}

std::optional<ResumedHandover> ResumeListener::try_accept() {
    if (!sock_ || !verify_socket_inode()) return std::nullopt;
    UniqueFd peer(::accept4(sock_.get(), nullptr, nullptr, SOCK_CLOEXEC));
    if (!peer) return std::nullopt;
    if (!trusted_peer_uid(peer.get())) return std::nullopt;

    pollfd pfd{peer.get(), POLLIN, 0};
    if (::poll(&pfd, 1, 1500) <= 0) return std::nullopt;

    // Receive 32-byte secret + 132-byte Selection payload + 2 SCM_RIGHTS FDs.
    std::array<char, 164> buf{};
    iovec iov{buf.data(), buf.size()};
    alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 2)]{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    const auto n = ::recvmsg(peer.get(), &msg, MSG_CMSG_CLOEXEC);
    UniqueFd fds[2];
    int fd_count = 0;
    for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            const std::size_t bytes = c->cmsg_len - CMSG_LEN(0);
            const int count = static_cast<int>(bytes / sizeof(int));
            for (int i = 0; i < count; ++i) {
                int raw = -1;
                std::memcpy(&raw, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
                if (fd_count < 2) fds[fd_count++] = UniqueFd(raw);
                else if (raw >= 0) ::close(raw);
            }
        }
    }

    auto reject_peer = [&] {
        const char no = 0;
        (void)::send(peer.get(), &no, 1, MSG_NOSIGNAL);
        if (++failed_attempts_ >= 3) close();
    };
    if (n != static_cast<ssize_t>(buf.size()) || fd_count != 2 || !fds[0] || !fds[1]) {
        reject_peer();
        return std::nullopt;
    }

    std::array<std::uint8_t, 32> provided{};
    std::memcpy(provided.data(), buf.data(), 32);
    protocol::Selection selection{};
    if (!constant_time_equal(provided, token_.secret) ||
        protocol::parse_selection({buf.data() + 32, 132}, selection) != protocol::WireError::None) {
        reject_peer();
        return std::nullopt;
    }

    const char ok = 1;
    (void)::send(peer.get(), &ok, 1, MSG_NOSIGNAL);
    failed_attempts_ = 0;
    return ResumedHandover{std::move(fds[0]), std::move(fds[1]), selection};
}

void ResumeListener::close() {
    sock_.reset();
    if (dir_ && inode_ && !name_.empty()) {
        if (verify_socket_inode()) (void)::unlinkat(dir_.get(), name_.c_str(), 0);
    }
    name_.clear();
    inode_.reset();
    dir_.reset();
    std::fill(token_.secret.begin(), token_.secret.end(), std::uint8_t{0});
}

bool handover_resume_session(const protocol::ParsedResumeRequest& request,
                             const protocol::Selection& selection,
                             int in_fd, int out_fd) {
    if (in_fd < 0 || out_fd < 0) return false;
    UniqueFd dir = open_resume_dir(false);
    if (!dir) return false;
    const std::string name = hex_id(request.id) + ".sock";
    if (!verify_private_socket(dir.get(), name)) return false;

    const auto addr = make_addr(pinned_path(dir.get(), name));
    if (!addr.sun_path[0]) return false;
    UniqueFd sock(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!sock) return false;
    if (::connect(sock.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) return false;
    if (!verify_private_socket(dir.get(), name) || !trusted_peer_uid(sock.get())) return false;

    const auto sel_bytes = protocol::payload_for(selection);
    if (sel_bytes.size() != 132) return false;
    std::array<char, 164> buf{};
    std::memcpy(buf.data(), request.secret.data(), 32);
    std::memcpy(buf.data() + 32, sel_bytes.data(), 132);

    iovec iov{buf.data(), buf.size()};
    alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 2)]{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int) * 2);
    const int send_fds[2] = {in_fd, out_fd};
    std::memcpy(CMSG_DATA(c), send_fds, sizeof(send_fds));

    if (::sendmsg(sock.get(), &msg, MSG_NOSIGNAL) != static_cast<ssize_t>(buf.size())) return false;
    pollfd pfd{sock.get(), POLLIN, 0};
    if (::poll(&pfd, 1, 2000) <= 0) return false;
    char ack = 0;
    return ::recv(sock.get(), &ack, 1, 0) == 1 && ack == 1;
}

}  // namespace xgshell::s01
