#include "common/host_quota.hpp"

#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <memory>
#include <signal.h>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {
using namespace xgshell::common;
namespace fs = std::filesystem;

void check(bool result, const char* reason) {
    if (!result) throw std::runtime_error(reason);
}

struct Registry {
    fs::path path;
    int directory = -1;
    Registry() {
        const auto* parent = std::getenv("TMPDIR");
        std::string name = (fs::path(parent ? parent : "/tmp") / "xgshell-quota-test-XXXXXX").string();
        check(::mkdtemp(name.data()) != nullptr, "create private registry");
        path = name;
        directory = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        check(directory >= 0, "open private registry");
    }
    ~Registry() {
        if (directory >= 0) ::close(directory);
        std::error_code error;
        fs::remove_all(path, error);
    }
};

void colocated_and_split() {
    Registry one, two;
    std::vector<std::unique_ptr<HostQuota>> local, remote;
    auto reserve_pair = [&](int remote_dir) {
        local.emplace_back(std::make_unique<HostQuota>(local_quota_mib, one.directory));
        remote.emplace_back(std::make_unique<HostQuota>(remote_quota_mib, remote_dir));
        check(*local.back() && *remote.back(), "admit pair");
    };
    for (unsigned count : {1U, 2U, 5U}) {
        for (unsigned i = 0; i < count; ++i) reserve_pair(one.directory);
        if (count == 5) {
            check(!HostQuota(local_quota_mib, one.directory), "sixth colocated client exceeds cap");
            remote.pop_back();
            check(static_cast<bool>(HostQuota(local_quota_mib, one.directory)), "release reopens admission");
        }
        local.clear();
        remote.clear();
        for (unsigned i = 0; i < count; ++i) reserve_pair(two.directory);
        check(static_cast<bool>(HostQuota(local_quota_mib, one.directory)), "split client budget still has room");
        check(static_cast<bool>(HostQuota(remote_quota_mib, two.directory)), "split server budget still has room");
        local.clear();
        remote.clear();
    }
}

void owner_exit() {
    Registry registry;
    int ready[2];
    check(::pipe(ready) == 0, "quota fixture pipe");
    const auto child = ::fork();
    check(child >= 0, "fork quota owner");
    if (child == 0) {
        ::close(ready[0]);
        HostQuota lease(2048, registry.directory);
        if (!lease || ::write(ready[1], "x", 1) != 1) _exit(2);
        for (;;) ::pause();
    }
    ::close(ready[1]);
    char signal;
    const auto notified = ::read(ready[0], &signal, 1);
    ::close(ready[0]);
    const bool refused = !HostQuota(1, registry.directory);
    const auto terminated = ::kill(child, SIGKILL);
    int status = 0;
    const auto reaped = ::waitpid(child, &status, 0);
    check(notified == 1 && refused && terminated == 0 && reaped == child &&
          WIFSIGNALED(status), "budget enforced while owner lives");
    check(static_cast<bool>(HostQuota(2048, registry.directory)), "kernel reclaims crashed owner's quota");
}

void duplicated_lease() {
    Registry registry;
    int shared = -1;
    {
        HostQuota owner(2048, registry.directory);
        check(static_cast<bool>(owner), "acquire full lease");
        shared = ::dup(owner.descriptor());
        check(shared >= 0, "duplicate the capture helper's lease");
    }
    const bool refused = !HostQuota(1, registry.directory);
    ::close(shared);
    check(refused, "lease remains while a helper still owns it");
    check(static_cast<bool>(HostQuota(2048, registry.directory)), "last descriptor returns capacity");
}

void unsuitable_registry() {
    Registry registry;
    fs::create_symlink("unrelated", registry.path / "quota");
    check(!HostQuota(1, registry.directory), "refuse registry symlink");
    check(fs::is_symlink(registry.path / "quota"), "leave symlink intact");
    fs::remove(registry.path / "quota");
    check(::mkfifoat(registry.directory, "quota", 0600) == 0, "create nonregular fixture");
    check(!HostQuota(1, registry.directory), "refuse nonregular or blocking registry");
}
}

int main() {
    try {
        colocated_and_split();
        owner_exit();
        duplicated_lease();
        unsuitable_registry();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
