#pragma once

#include "client/session_stats.hpp"

#include <atomic>

namespace xgshell::client {

struct DamageRequest {
    bool visible;
    Deadline due;
    enum Result { Pending, Failed, Applied };
    std::atomic<Result> result{Pending};
};

struct WorkerState {
    unsigned stage = 1;
    bool accepted_content = false;
    bool ended = false;
    bool stopping = false;
    std::uint16_t error = 12;
    const char* detail = "session startup failed";
    transport::RemoteExit exit{transport::RemoteExitKind::Failure, 0, false};
    std::uint64_t stop_request = 0;
    std::string diagnostic;
};

// Local control loop reads snapshots and accepted_content turns true only after GUI commit.
class WorkerBackend {
public:
    virtual ~WorkerBackend() = default;
    virtual WorkerState advance(Deadline now) = 0;
    virtual SessionStats statistics() = 0;
    virtual std::optional<MonitorStats> monitor_stats() { return {}; }
    virtual bool set_damage(std::shared_ptr<DamageRequest>) { return false; }
    virtual void stop(unsigned reason, Deadline now) = 0;
    virtual int wake_fd() const { return -1; }
    virtual void drain_wake() {}
};

int serve_worker(Connection launcher, const LaunchOptions& launch, WorkerBackend& backend);
int worker_main(int fd, const std::string& config = {});
int run_graphical_worker(Connection launcher, const LaunchOptions& launch,
                         std::unique_ptr<transport::SshChannel> channel, Deadline start,
                         const std::string& config = {});

}  // namespace xgshell::client
