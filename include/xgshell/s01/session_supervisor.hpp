#pragma once

#include <cstdint>
#include <cstddef>
#include <memory>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include <sys/types.h>

namespace xgshell::s01 {

class SessionRuntime;

enum class ProcessKind {
    ApplicationGroup,
    WindowManager,
    Xvfb,
    Ssh,
    LocalWorker,
};

struct OwnedProcess {
    pid_t pid = -1;
    pid_t pgid = -1;
    std::uint64_t start_time_ticks = 0;
    ProcessKind kind = ProcessKind::ApplicationGroup;
    std::string label;
    bool reaped = false;
    bool cleanup_complete = false;
    bool private_group = false;
};

struct SessionResources {
    std::string display;
    std::string xauthority;
    std::string wm_config;
    std::string runtime_directory;
    std::string xvfb_log;
    std::string wm_log;
    std::string application_log;
    bool private_wm_config = false;
};

struct ApplicationExit {
    int status;
    bool signaled;
};

enum class StopFailure { OwnershipLost, SignalFailed, TimedOut, ReapFailed };

struct StopIssue {
    ProcessKind process;
    StopFailure reason;
    std::string message;
};

struct StopReport {
    bool complete = true;
    std::vector<StopIssue> errors;
};

class SessionSupervisor {
public:
    explicit SessionSupervisor(SessionResources resources);
    ~SessionSupervisor();

    const std::vector<OwnedProcess>& processes() const { return processes_; }
    bool still_owned(const OwnedProcess& process) const;

    // Preserve the group leader's PID until stop_ordered finishes signaling.
    bool application_exit(std::optional<int>& status, std::string* error = nullptr) const;
    // Report the leader status once the whole owned application group has exited.
    bool application_outcome(std::optional<ApplicationExit>& status, std::string* error = nullptr) const;

    // Start only the session-owned infrastructure. These methods never use a
    // shell and never consult or modify the user's normal desktop settings.
    bool start_xvfb(unsigned width, unsigned height, unsigned depth,
                    std::string* error = nullptr);
    // The supervised startup can be canceled while a display child is waiting.
    bool start_xvfb(unsigned width, unsigned height, unsigned depth, std::string* error,
                    const std::function<bool()>& canceled);
    bool check_readiness(bool wm, const std::function<bool()>& canceled);
    bool wait_for_x_ready(unsigned timeout_ms,
                          std::string* error = nullptr);
    bool start_openbox(std::string* error = nullptr);
    bool wait_for_wm_ready(unsigned timeout_ms,
                           std::string* error = nullptr);
    bool launch_application(const std::vector<std::string>& argv,
                            std::string* error = nullptr);

    // Stop in the approved app-group -> WM -> Xvfb order. A TERM grace period
    // is followed by KILL only for the same verified process identity.
    StopReport stop_ordered(unsigned term_grace_ms = 5000,
                            unsigned kill_grace_ms = 1000);

    // Remove only artifacts created by this supervisor, after process stop.
    bool cleanup_owned_files(std::string* error = nullptr) const;

    const SessionResources& resources() const { return resources_; }

private:
    OwnedProcess* find_process(ProcessKind kind);
    const OwnedProcess* find_process(ProcessKind kind) const;

    SessionResources resources_;
    std::unique_ptr<SessionRuntime> runtime_;
    bool x_ready_ = false;
    bool wm_ready_ = false;
    std::vector<OwnedProcess> processes_;
    std::optional<OwnedProcess> readiness_probe_;
};

}  // namespace xgshell::s01
