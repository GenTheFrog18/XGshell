#pragma once

#include "s01/session_stats.hpp"

namespace xgshell::s01::local {

struct WorkerState {
    unsigned stage = 1;
    bool accepted_content = false;
    bool ended = false;
    bool stopping = false;
    std::uint16_t error = 12;
    const char* detail = "session startup failed";
    RemoteExit exit{RemoteExitKind::Failure, 0, false};
    std::uint64_t stop_request = 0;
    std::string diagnostic;
};

// The local control loop observes a backend snapshot. Production only sets
// accepted_content after the client controller records local presentation.
class WorkerBackend {
public:
    virtual ~WorkerBackend() = default;
    virtual WorkerState advance(Deadline now) = 0;
    virtual SessionStats statistics() = 0;
    virtual void stop(unsigned reason, Deadline now) = 0;
    virtual int wake_fd() const { return -1; }
    virtual void drain_wake() {}
};

int serve_worker(Connection launcher, const LaunchOptions& launch, WorkerBackend& backend);
int worker_main(int fd, const std::string& config = {});
int run_graphical_worker(Connection launcher, const LaunchOptions& launch,
                         std::unique_ptr<SshChannel> channel, Deadline start);

}  // namespace xgshell::s01::local
