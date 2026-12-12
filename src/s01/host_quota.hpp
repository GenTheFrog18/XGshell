#pragma once

#include <cstdint>

namespace xgshell::s01 {

constexpr unsigned local_media_mib = 160;
constexpr unsigned remote_media_mib = 128;
constexpr unsigned capture_media_mib = 80;
// Include a finite allowance for control queues and other tracked data
// outside the explicit media pools. These are provisional ceilings.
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

} // namespace xgshell::s01
