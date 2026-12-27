#pragma once
#include "client/session_stats.hpp"
#include <deque>

namespace xgshell::client {
struct Reading {
    std::string utc;
    double elapsed = 0;
    MonitorStats stats;
    Interval interval;
    bool valid = false, extended = false, gap = false;
};
struct Measurement {
    std::string session, id;
    std::deque<Reading> rows;
    bool truncated = false;
    void add(Reading row);
};
std::string export_csv(const Measurement &measurement);
struct SessionList {
    std::vector<SessionId> ids;
    bool limited = false, unavailable = false;
};
SessionList discover_sessions();
int list_sessions();
int check_destination(std::string_view dest, const std::function<bool()>& canceled);
int open_monitor(int argc, char **argv);
} // namespace xgshell::client
