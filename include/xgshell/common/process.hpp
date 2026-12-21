#pragma once

#include <cstdint>
#include <string>
#include <sys/types.h>
#include <vector>

namespace xgshell::common {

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

}  // namespace xgshell::common
