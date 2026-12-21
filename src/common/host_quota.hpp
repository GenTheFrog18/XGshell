#pragma once

#include <cstdint>

namespace xgshell::common {

constexpr unsigned local_media_mib = 160;
constexpr unsigned remote_media_mib = 128;
constexpr unsigned capture_media_mib = 80;
// Per-session memory ceilings including control queues and tracked media pools.
constexpr unsigned local_quota_mib = local_media_mib + 16;
constexpr unsigned remote_quota_mib = remote_media_mib + capture_media_mib + 16;

class HostQuota {
public:
    explicit HostQuota(unsigned mib);
    // Takes a verified private directory descriptor for component tests.
    HostQuota(unsigned mib, int private_directory);
    HostQuota(const HostQuota&) = delete;
    HostQuota& operator=(const HostQuota&) = delete;
    ~HostQuota();

    explicit operator bool() const { return file_ >= 0; }
    int descriptor() const { return file_; }

private:
    int file_ = -1;
};

}  // namespace xgshell::common
