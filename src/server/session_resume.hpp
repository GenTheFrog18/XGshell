#pragma once

#include "common/posix_utils.hpp"
#include "xgshell/protocol/wire.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>

namespace xgshell::server {

struct ResumedHandover {
    common::UniqueFd in_fd;
    common::UniqueFd out_fd;
    protocol::Selection selection;
};

// Constant-time secret check to prevent timing leaks (CWE-208).
[[nodiscard]] bool constant_time_equal(const std::array<std::uint8_t, 32>& a,
                                       const std::array<std::uint8_t, 32>& b) noexcept;

// Server-side private 0700/0600 SO_PEERCRED resume listener with SCM_RIGHTS FD handover.
class ResumeListener {
public:
    ResumeListener() = default;
    ~ResumeListener();
    ResumeListener(const ResumeListener&) = delete;
    ResumeListener& operator=(const ResumeListener&) = delete;

    [[nodiscard]] bool open(std::uint32_t keep_alive_seconds);
    [[nodiscard]] int fd() const noexcept { return sock_.get(); }
    [[nodiscard]] const protocol::ParsedResumeToken& token() const noexcept { return token_; }
    [[nodiscard]] bool active() const noexcept { return static_cast<bool>(sock_); }

    // Accepts one verified peer handover or returns nullopt if none ready / rejected.
    [[nodiscard]] std::optional<ResumedHandover> try_accept();
    void close();

private:
    bool verify_socket_inode() const;

    common::UniqueFd dir_;
    common::UniqueFd inode_;
    common::UniqueFd sock_;
    std::string name_;
    protocol::ParsedResumeToken token_{};
    unsigned failed_attempts_ = 0;
};

// Returning server helper hands live stdio FDs and negotiated selection to the original server.
[[nodiscard]] bool handover_resume_session(const protocol::ParsedResumeRequest& request,
                                           const protocol::Selection& selection,
                                           int in_fd, int out_fd);

}  // namespace xgshell::server
