#pragma once

#include "xgshell/common/process.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace xgshell::common {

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

// Inspect child exit without reaping so the supervisor stays the sole reaper.
std::optional<bool> application_group_empty(const OwnedProcess& leader);
bool child_exit(const OwnedProcess& child, std::optional<int>& status, std::string* error);
bool child_outcome(const OwnedProcess& child, std::optional<ApplicationExit>& status, std::string* error);
bool reap_child(OwnedProcess& child, int timeout_ms, std::optional<int>* status = nullptr);
std::optional<StopIssue> stop_child(OwnedProcess& child, unsigned term_ms, unsigned kill_ms);

}  // namespace xgshell::common
