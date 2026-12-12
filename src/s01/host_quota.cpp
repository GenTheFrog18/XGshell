#include "s01/host_quota.hpp"

#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace xgshell::s01 {
namespace {

using namespace std::chrono_literals;

constexpr unsigned unit_mib = 16;
constexpr unsigned host_units = 2048 / unit_mib;
constexpr int directory_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

bool private_directory(int fd) {
    struct stat info{};
    return ::fstat(fd, &info) == 0 && info.st_uid == ::geteuid() &&
           (info.st_mode & 07777) == 0700 && S_ISDIR(info.st_mode);
}

int open_quota_directory() {
    const auto uid = std::to_string(::geteuid());
    const auto path = "/run/user/" + uid;
    int parent = ::open(path.c_str(), directory_flags);
    const char* leaf = "xgshell-quota";
    std::string fallback;
    if (parent < 0) {
        if (errno != ENOENT) return -1;
        parent = ::open("/tmp", directory_flags);
        if (parent < 0) return -1;
        struct stat info{};
        if (::fstat(parent, &info) != 0 || info.st_uid != 0 || !(info.st_mode & S_ISVTX)) {
            ::close(parent);
            return -1;
        }
        fallback = "xgshell-" + uid;
        leaf = fallback.c_str();
    } else if (!private_directory(parent)) {
        ::close(parent);
        return -1;
    }
    const auto created = ::mkdirat(parent, leaf, 0700);
    const auto child = created == 0 || errno == EEXIST ? ::openat(parent, leaf, directory_flags) : -1;
    ::close(parent);
    return child;
}

int change_lock(int fd, short type, off_t offset) {
    struct flock range{};
    range.l_type = type;
    range.l_whence = SEEK_SET;
    range.l_start = offset;
    range.l_len = 1;
    return ::fcntl(fd, F_OFD_SETLK, &range);
}

bool busy() {
    return errno == EACCES || errno == EAGAIN || errno == EINTR;
}

int take_quota(unsigned mib, int directory) {
    if (!mib || mib > host_units * unit_mib || !private_directory(directory)) return -1;
    const int fd = ::openat(directory, "quota", O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) return -1;
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() ||
        (info.st_mode & 07777) != 0600 || info.st_nlink != 1) {
        ::close(fd);
        return -1;
    }

    // Byte zero serializes all-or-nothing admission. Other bytes represent
    // fixed-size units. OFD locks belong to this open file description, so
    // the kernel releases them on last close without a PID or stale record.
    const auto until = std::chrono::steady_clock::now() + 100ms;
    while (change_lock(fd, F_WRLCK, 0) != 0) {
        if (!busy() || std::chrono::steady_clock::now() >= until) {
            ::close(fd);
            return -1;
        }
        std::this_thread::sleep_for(1ms);
    }
    unsigned needed = (mib + unit_mib - 1) / unit_mib;
    for (unsigned unit = 1; unit <= host_units && needed; ++unit) {
        if (change_lock(fd, F_WRLCK, unit) == 0) --needed;
        else if (!busy()) break;
    }
    if (needed || change_lock(fd, F_UNLCK, 0) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}
}

HostQuota::HostQuota(unsigned mib) {
    const auto directory = open_quota_directory();
    if (directory < 0) return;
    file_ = take_quota(mib, directory);
    ::close(directory);
}

HostQuota::HostQuota(unsigned mib, int directory) : file_(take_quota(mib, directory)) {}

HostQuota::~HostQuota() {
    if (file_ >= 0) ::close(file_);
}

} // namespace xgshell::s01
