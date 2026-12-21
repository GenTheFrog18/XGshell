#pragma once

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

namespace xgshell::common {

class UniqueFd {
public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    ~UniqueFd() { reset(); }
    UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }
    [[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }
    void reset(int fd = -1) noexcept {
        if (fd_ >= 0) ::close(fd_);
        fd_ = fd;
    }

private:
    int fd_ = -1;
};

[[nodiscard]] inline bool set_nonblocking(int fd) noexcept {
    const int flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

[[nodiscard]] inline bool adopt_above_stderr(UniqueFd& owner, int fd) noexcept {
    owner.reset(fd);
    if (fd > STDERR_FILENO) return true;
    const int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (moved < 0) return false;
    owner.reset(moved);
    return true;
}

[[nodiscard]] inline bool fill_random(std::span<std::uint8_t> out) noexcept {
    std::size_t offset = 0;
    while (offset < out.size()) {
        const auto got = ::getrandom(out.data() + offset, out.size() - offset, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        offset += static_cast<std::size_t>(got);
    }
    return true;
}

[[nodiscard]] inline std::string hex_encode(std::span<const std::uint8_t> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2U);
    for (const std::uint8_t b : bytes) {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 15U]);
    }
    return out;
}

template <typename Fn>
[[nodiscard]] inline bool resolve_symbol(void* handle, const char* name, Fn& out) noexcept {
    void* sym = ::dlsym(handle, name);
    if (!sym) return false;
    std::memcpy(&out, &sym, sizeof(out));
    return true;
}

inline void explicit_zero(void* data, std::size_t bytes) noexcept {
    if (data && bytes > 0) ::explicit_bzero(data, bytes);
}

[[nodiscard]] inline bool mode_is(const struct stat& st, mode_t mode) noexcept {
    return (st.st_mode & 07777) == mode && st.st_uid == ::geteuid();
}

[[nodiscard]] inline bool is_private_dir(int fd) noexcept {
    struct stat st{};
    return fd >= 0 && ::fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) && mode_is(st, 0700);
}

[[nodiscard]] inline bool trusted_peer_uid(int fd, uid_t expected_uid = ::geteuid()) noexcept {
    ucred cred{};
    socklen_t len = sizeof(cred);
    return ::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 &&
           len == sizeof(cred) && cred.uid == expected_uid;
}

[[nodiscard]] inline UniqueFd open_private_runtime_dir(const char* runtime_leaf,
                                                       const char* tmp_prefix,
                                                       bool create) {
    const auto* runtime = std::getenv("XDG_RUNTIME_DIR");
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    const bool has_runtime = runtime && *runtime;
    const std::filesystem::path root = has_runtime ? runtime : "/tmp";
    if (!root.is_absolute() || root != root.lexically_normal()) return {};
    UniqueFd parent(::open(root.c_str(), flags));
    if (!parent) return {};
    struct stat st{};
    if (has_runtime) {
        if (!is_private_dir(parent.get())) return {};
    } else if (::fstat(parent.get(), &st) != 0 || st.st_uid != 0 || !(st.st_mode & S_ISVTX)) {
        return {};
    }
    const std::string leaf = has_runtime
        ? std::string(runtime_leaf)
        : (std::string(tmp_prefix) + std::to_string(::geteuid()));
    if (create && ::mkdirat(parent.get(), leaf.c_str(), 0700) != 0 && errno != EEXIST) return {};
    UniqueFd dir(::openat(parent.get(), leaf.c_str(), flags));
    if (!is_private_dir(dir.get())) return {};
    return dir;
}

[[nodiscard]] inline UniqueFd open_pidfd(pid_t pid) noexcept {
#ifdef SYS_pidfd_open
    if (pid <= 0) return {};
    const long fd = ::syscall(SYS_pidfd_open, pid, 0U);
    if (fd >= 0) return UniqueFd(static_cast<int>(fd));
#else
    (void)pid;
#endif
    return {};
}

// Waits on a pidfd until exit or timeout and returns 1 on exit, 0 on timeout, or -1 on error.
[[nodiscard]] inline int wait_pidfd(int pidfd, int timeout_ms) noexcept {
    if (pidfd < 0) return -1;
    pollfd pfd{pidfd, POLLIN, 0};
    for (;;) {
        const int r = ::poll(&pfd, 1, timeout_ms);
        if (r < 0 && errno == EINTR) continue;
        if (r > 0) return 1;
        return r;
    }
}

[[nodiscard]] inline std::string make_exact_buffer(std::size_t bytes) {
    if (bytes <= 64) return std::string(bytes, '\0');
    std::string out;
    out.reserve(bytes);
    out.resize_and_overwrite(bytes, [](char*, std::size_t count) noexcept { return count; });
    return out;
}

class EventFd {
public:
    EventFd() noexcept : fd_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {}
    [[nodiscard]] int fd() const noexcept { return fd_.get(); }
    [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(fd_); }
    void notify() const noexcept {
        if (!fd_) return;
        const std::uint64_t one = 1;
        while (::write(fd_.get(), &one, sizeof(one)) < 0 && errno == EINTR) {}
    }
    void drain() const noexcept {
        if (!fd_) return;
        std::uint64_t val = 0;
        ssize_t n = 0;
        while ((n = ::read(fd_.get(), &val, sizeof(val))) > 0 || (n < 0 && errno == EINTR)) {}
    }

private:
    UniqueFd fd_;
};

}  // namespace xgshell::common
