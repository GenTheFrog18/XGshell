#pragma once

#include "xgshell/s01/session_supervisor.hpp"

#include <utility>

namespace xgshell::s01 {

struct ChildStreams {
    int input;
    int output;
    int diagnostics;
    bool inherit_terminal = false;
};

bool enable_child_reaping(std::string* error);
bool spawn_child(OwnedProcess& child, const std::vector<std::string>& argv,
                 const std::vector<std::pair<std::string, std::string>>& environment,
                 int log_fd, int display_fd, std::string* error,
                 const ChildStreams* streams = nullptr);

// Observe exit without releasing the child's PID. The supervisor is its sole reaper.
// Check only after observing the application leader exit without reaping it.
std::optional<bool> application_group_empty(const OwnedProcess& leader);
bool child_exit(const OwnedProcess& child, std::optional<int>& status, std::string* error);
bool child_outcome(const OwnedProcess& child, std::optional<ApplicationExit>& status, std::string* error);
std::optional<StopIssue> stop_child(OwnedProcess& child, unsigned term_ms, unsigned kill_ms);

}  // namespace xgshell::s01
