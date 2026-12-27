#pragma once
#include "client/session_stats.hpp"
#include <deque>

namespace xgshell::client {
struct Reading {
    std::string utc;
    double elapsed = 0;
    MonitorStats stats;
    Interval interval;
    bool valid = false, extended = false;
};
struct Measurement {
    std::string session, id;
    std::deque<Reading> rows;
    bool truncated = false;
    void add(Reading row);
};
int open_monitor(int argc, char** argv);
}
