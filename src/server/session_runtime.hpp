#pragma once

#include "xgshell/common/process.hpp"

#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace xgshell::server {

// Owns the directory handles used to create and clean up session artifacts.
class SessionRuntime {
public:
    SessionRuntime() = default;
    ~SessionRuntime();
    SessionRuntime(const SessionRuntime&) = delete;
    SessionRuntime& operator=(const SessionRuntime&) = delete;

    bool prepare(const common::SessionResources& resources, std::string* error);
    int log_descriptor(const std::string& path) const;
    bool cleanup(std::string* error) const;

private:
    struct Entry {
        std::string name;
        dev_t device;
        ino_t inode;
        bool directory;
        int handle;
    };

    bool remember(const std::string& name, int fd, bool directory, std::string* error);
    bool create_file(const std::string& name, bool authority, std::string* error, std::string_view contents = {});

    int parent_ = -1;
    int directory_ = -1;
    bool created_directory_ = false;
    std::string directory_name_;
    std::vector<Entry> entries_;
};

}  // namespace xgshell::server
