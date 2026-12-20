#pragma once

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <span>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <unistd.h>
#include <utility>

namespace xgshell::s01 {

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
        while (::read(fd_.get(), &val, sizeof(val)) > 0 || errno == EINTR) {}
    }

private:
    UniqueFd fd_;
};

}  // namespace xgshell::s01
