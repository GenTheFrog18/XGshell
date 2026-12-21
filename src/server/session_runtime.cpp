#include "server/session_runtime.hpp"
#include "common/posix_utils.hpp"
#include "xgshell/server/session_supervisor.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

namespace xgshell::server {
namespace {

using common::SessionResources;
using common::fill_random;
namespace fs = std::filesystem;
constexpr int directory_flags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

bool fail(std::string* error, const std::string& message) {
    if (error) *error = message;
    return false;
}

bool system_error(std::string* error, const char* action) {
    const int code = errno;
    return fail(error, std::string(action) + ": " + std::strerror(code));
}

bool absolute_clean(const fs::path& path) {
    return path.is_absolute() && path == path.lexically_normal() &&
           !path.filename().empty() && path.filename() != "." && path.filename() != "..";
}

int open_trusted_parent(const fs::path& path) {
    int fd = ::open("/", directory_flags);
    bool behind_private_directory = false;
    for (const auto& component : path.relative_path()) {
        if (fd < 0) return -1;
        const int next = ::openat(fd, component.c_str(), directory_flags);
        const int open_error = errno;
        ::close(fd);
        if (next < 0) {
            errno = open_error;
            return -1;
        }
        fd = next;
        struct stat info{};
        if (::fstat(fd, &info) != 0 ||
            (info.st_uid != 0 && info.st_uid != ::geteuid()) ||
            (!behind_private_directory && (info.st_mode & 0022) && !(info.st_mode & S_ISVTX))) {
            ::close(fd);
            errno = EACCES;
            return -1;
        }
        if (info.st_uid == ::geteuid() && (info.st_mode & 0077) == 0) {
            behind_private_directory = true;
        }
    }
    return fd;
}

bool valid_wm_config(const fs::path& path) {
    if (!absolute_clean(path)) return false;
    const int parent = open_trusted_parent(path.parent_path());
    if (parent < 0) return false;
    struct stat info{};
    const bool valid = ::fstatat(parent, path.filename().c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0 &&
                       S_ISREG(info.st_mode) && (info.st_uid == ::geteuid() || info.st_uid == 0) &&
                       !(info.st_mode & 0022);
    ::close(parent);
    return valid;
}

bool write_authority(int fd, std::string* error) {
    // Write one big-endian FamilyWild MIT-MAGIC-COOKIE-1 record for this private display.
    constexpr unsigned char header[] = {
        0xff, 0xff, 0, 0, 0, 0, 0, 18,
        'M', 'I', 'T', '-', 'M', 'A', 'G', 'I', 'C', '-', 'C', 'O', 'O', 'K', 'I', 'E', '-', '1',
        0, 16,
    };
    std::array<std::uint8_t, sizeof(header) + 16> record{};
    std::memcpy(record.data(), header, sizeof(header));
    if (!fill_random(std::span<std::uint8_t>(record).subspan(sizeof(header)))) {
        return fail(error, "could not obtain a random Xauthority cookie");
    }
    std::size_t offset = 0;
    while (offset < record.size()) {
        const auto count = ::write(fd, record.data() + offset, record.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return fail(error, "could not write the Xauthority record");
        offset += static_cast<std::size_t>(count);
    }
    return true;
}

}  // namespace

SessionRuntime::~SessionRuntime() {
    for (const auto& entry : entries_) ::close(entry.handle);
    if (directory_ >= 0) ::close(directory_);
    if (parent_ >= 0) ::close(parent_);
}

bool SessionRuntime::remember(const std::string& name, int fd, bool directory, std::string* error) {
    struct stat info{};
    if (::fstat(fd, &info) != 0) return system_error(error, "identify new session artifact");
    // Keep the inode alive so a replacement cannot acquire its identity.
    const int handle = ::fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (handle < 0) {
        const int duplicate_error = errno;
        ::unlinkat(directory_, name.c_str(), directory ? AT_REMOVEDIR : 0);
        errno = duplicate_error;
        return system_error(error, "pin new session artifact");
    }
    entries_.push_back(Entry{name, info.st_dev, info.st_ino, directory, handle});
    return true;
}

bool SessionRuntime::create_file(const std::string& name, bool authority, std::string* error,
                                 std::string_view contents) {
    if (name.empty()) return true;
    const int fd = ::openat(directory_, name.c_str(),
                           O_WRONLY | O_APPEND | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return system_error(error, authority ? "create private Xauthority" : "create private log");
    bool ok = remember(name, fd, false, error) &&
                    (::fchmod(fd, 0600) == 0 || system_error(error, "set private file permissions")) &&
                    (!authority || write_authority(fd, error));
    while (ok && !contents.empty()) {
        const auto count = ::write(fd, contents.data(), contents.size());
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) ok = system_error(error, "write private Openbox configuration");
        else contents.remove_prefix(static_cast<std::size_t>(count));
    }
    if (::close(fd) != 0 && ok) return system_error(error, "close session file");
    return ok;
}

bool SessionRuntime::prepare(const common::SessionResources& resources, std::string* error) {
    const fs::path runtime(resources.runtime_directory);
    if (!absolute_clean(runtime) || runtime.filename().string().rfind("xgshell-", 0) != 0) {
        return fail(error, "runtime must be an absolute, normalized xgshell-* directory");
    }
    for (const auto* value : {&resources.xauthority, &resources.xvfb_log,
                             &resources.wm_log, &resources.application_log}) {
        if (value->empty() && value != &resources.xauthority) continue;
        const fs::path path(*value);
        if (!absolute_clean(path) || path.parent_path() != runtime ||
            path.filename() == "xdg-config") {
            return fail(error, "authority and log files must be direct children of the runtime");
        }
    }

    parent_ = open_trusted_parent(runtime.parent_path());
    if (parent_ < 0) return system_error(error, "open trusted runtime parent");
    directory_name_ = runtime.filename().string();
    if (::mkdirat(parent_, directory_name_.c_str(), 0700) == 0) {
        created_directory_ = true;
    } else if (errno != EEXIST || resources.private_wm_config) {
        return system_error(error, "create private runtime directory");
    }
    const int directory = ::openat(parent_, directory_name_.c_str(), directory_flags);
    if (directory < 0) return system_error(error, "open private runtime directory");
    struct stat info{};
    if (::fstat(directory, &info) != 0 || info.st_uid != ::geteuid() ||
        (info.st_mode & 07777) != 0700) {
        ::close(directory);
        return fail(error, "runtime directory must be owned by this user with mode 0700");
    }
    directory_ = directory;
    if (resources.private_wm_config) {
        if (fs::path(resources.wm_config) != runtime / "openbox.xml" ||
            !create_file("openbox.xml", false, error,
                         "<openbox_config xmlns=\"http://openbox.org/3.4/rc\">"
                         "<theme><keepBorder>no</keepBorder></theme>"
                         "<applications><application class=\"*\"><decor>no</decor></application></applications>"
                         "</openbox_config>\n")) return false;
    } else if (!valid_wm_config(resources.wm_config)) {
        return fail(error, "Openbox config must be an absolute, non-symlinked regular file with safe ownership and permissions");
    }

    if (!create_file(fs::path(resources.xauthority).filename().string(), true, error)) return false;
    for (const auto* log : {&resources.xvfb_log, &resources.wm_log, &resources.application_log}) {
        if (!create_file(fs::path(*log).filename().string(), false, error)) return false;
    }

    if (::mkdirat(directory_, "xdg-config", 0700) != 0) {
        return system_error(error, "create private Openbox configuration directory");
    }
    const int config = ::openat(directory_, "xdg-config", directory_flags);
    if (config < 0) return system_error(error, "open private Openbox configuration directory");
    const bool ok = remember("xdg-config", config, true, error);
    ::close(config);
    return ok;
}

int SessionRuntime::log_descriptor(const std::string& path) const {
    if (path.empty()) return -1;
    const auto name = fs::path(path).filename().string();
    for (const auto& entry : entries_) {
        if (entry.name == name) return entry.handle;
    }
    return -1;
}

bool SessionRuntime::cleanup(std::string* error) const {
    if (directory_ < 0) return !created_directory_ ||
        fail(error, "cannot verify the newly created runtime for cleanup");
    bool complete = true;
    for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
        struct stat current{};
        if (::fstatat(directory_, it->name.c_str(), &current, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) continue;
            complete = fail(error, "could not verify session artifact " + it->name);
        } else if (current.st_dev != it->device || current.st_ino != it->inode) {
            complete = fail(error, "session artifact was replaced: " + it->name);
        } else if (::unlinkat(directory_, it->name.c_str(), it->directory ? AT_REMOVEDIR : 0) != 0) {
            complete = fail(error, "could not remove session artifact " + it->name);
        }
    }
    if (!created_directory_ || !complete) return complete;
    struct stat original{}, current{};
    if (::fstat(directory_, &original) != 0) return system_error(error, "identify runtime for cleanup");
    if (::fstatat(parent_, directory_name_.c_str(), &current, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT || system_error(error, "verify runtime for cleanup");
    }
    if (current.st_dev != original.st_dev || current.st_ino != original.st_ino) {
        return fail(error, "runtime directory was replaced");
    }
    return ::unlinkat(parent_, directory_name_.c_str(), AT_REMOVEDIR) == 0 ||
           system_error(error, "remove empty runtime directory");
}

}  // namespace xgshell::server
