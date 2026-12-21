#pragma once

#include "xgshell/common/process.hpp"
#include "xgshell/transport/session_controller.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace xgshell::server {

class SessionRuntime;

class SessionSupervisor {
public:
    explicit SessionSupervisor(common::SessionResources resources);
    ~SessionSupervisor();

    const std::vector<common::OwnedProcess>& processes() const { return processes_; }
    bool still_owned(const common::OwnedProcess& process) const;

    // Preserve the group leader's PID until stop_ordered finishes signaling.
    bool application_exit(std::optional<int>& status, std::string* error = nullptr) const;
    // Report the leader status once the whole owned application group has exited.
    bool application_outcome(std::optional<common::ApplicationExit>& status, std::string* error = nullptr) const;

    // Starts isolated session processes without using a shell or desktop config.
    bool start_xvfb(unsigned width, unsigned height, unsigned depth,
                    std::string* error = nullptr);
    // The supervised startup can be canceled while a display child is waiting.
    bool start_xvfb(unsigned width, unsigned height, unsigned depth, std::string* error,
                    const std::function<bool()>& canceled);
    bool check_readiness(bool wm, const std::function<bool()>& canceled);
    bool wait_for_x_ready(unsigned timeout_ms, std::string* error = nullptr);
    bool start_openbox(std::string* error = nullptr);
    bool wait_for_wm_ready(unsigned timeout_ms, std::string* error = nullptr);
    bool launch_application(const std::vector<std::string>& argv,
                            std::string* error = nullptr,
                            const std::vector<std::pair<std::string, std::string>>& extra_env = {});

    // Stops app group, then WM, then Xvfb using TERM then KILL on verified PIDs.
    common::StopReport stop_ordered(unsigned term_grace_ms = 1200,
                                    unsigned kill_grace_ms = 500);

    // Remove only artifacts created by this supervisor, after process stop.
    bool cleanup_owned_files(std::string* error = nullptr) const;

    const common::SessionResources& resources() const { return resources_; }

private:
    common::OwnedProcess* find_process(common::ProcessKind kind);
    const common::OwnedProcess* find_process(common::ProcessKind kind) const;

    common::SessionResources resources_;
    std::unique_ptr<SessionRuntime> runtime_;
    bool x_ready_ = false;
    bool wm_ready_ = false;
    std::vector<common::OwnedProcess> processes_;
    std::optional<common::OwnedProcess> readiness_probe_;
};

int run_controlled_stdio_session(transport::SessionTiming timing = {}, bool graphics = false);
int run_readiness_probe(const char* mode);
int run_capture_source();

}  // namespace xgshell::server
