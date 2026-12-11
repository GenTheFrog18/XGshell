#pragma once

#include <cstdint>
#include <cstddef>
#include <memory>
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
};

struct OwnedProcess {
    pid_t pid = -1;
    pid_t pgid = -1;
    std::uint64_t start_time_ticks = 0;
    ProcessKind kind = ProcessKind::ApplicationGroup;
    std::string label;
};

struct SessionResources {
    std::string display;
    std::string xauthority;
    std::string wm_config;
    std::string runtime_directory;
    std::string xvfb_log;
    std::string wm_log;
    std::string application_log;
};

struct StopReport {
    bool complete = true;
    std::vector<std::string> errors;
};

class SessionSupervisor {
public:
    explicit SessionSupervisor(SessionResources resources);
    ~SessionSupervisor();

    void record_process(OwnedProcess process);
    const std::vector<OwnedProcess>& processes() const { return processes_; }

    // Guarded ownership check used before any signal. It verifies PID start
    // time and PGID, preventing PID/PGID reuse from broadening the target.
    bool still_owned(const OwnedProcess& process) const;

    // These methods signal only a previously recorded and currently verified
    // process. No process-name matching, pkill, or killall is permitted.
    bool request_process_signal(const OwnedProcess& process, int signal,
                                std::string* error = nullptr) const;
    bool request_group_signal(const OwnedProcess& process, int signal,
                             std::string* error = nullptr) const;

    // Start only the session-owned infrastructure. These methods never use a
    // shell and never consult or modify the user's normal desktop settings.
    bool start_xvfb(unsigned width, unsigned height, unsigned depth,
                    std::string* error = nullptr);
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

    static std::optional<std::uint64_t> process_start_time(pid_t pid);

private:
    bool record_child(pid_t pid, ProcessKind kind, const std::string& label,
                      std::string* error);
    OwnedProcess* find_process(ProcessKind kind);
    const OwnedProcess* find_process(ProcessKind kind) const;
    bool wait_for_process(const OwnedProcess& process, bool process_group,
                          unsigned timeout_ms) const;

    SessionResources resources_;
    std::unique_ptr<SessionRuntime> runtime_;
    bool x_ready_ = false;
    bool wm_ready_ = false;
    std::vector<OwnedProcess> processes_;
};

}  // namespace xgshell::s01
