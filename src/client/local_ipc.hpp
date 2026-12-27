#pragma once

#include "common/posix_utils.hpp"
#include "xgshell/transport/session_controller.hpp"

#include <array>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace xgshell::client {

using Clock = std::chrono::steady_clock;
using SessionId = std::array<unsigned char, 16>;
using Fd = common::UniqueFd;
using transport::Deadline;
using transport::SessionTiming;

enum class Kind : std::uint16_t {
    Attach = 1, StatusQuery, Accept, Reject, StartupResult, Status, SessionEnded, Terminate, Diagnostic,
    StatsQuery, Stats, MonitorQueryV1, MonitorV1, SetDamageV1, DamageV1,
};
enum class Progress { Ready, Wait, Closed, Invalid };

struct Message {
    Kind kind;
    std::string body;
};

std::optional<SessionId> make_id();
std::optional<SessionId> parse_id(std::string_view text);
std::string id_text(const SessionId& session);
std::string id_body(const SessionId& session);
bool matches_id(std::string_view body, const SessionId& id);
bool trusted_peer(int fd, uid_t owner);
std::string encode(const Message& message);
bool valid_message(const Message& message, bool from_worker);

class Connection {
public:
    explicit Connection(Fd fd, bool read_worker) : fd_(std::move(fd)), read_worker_(read_worker) {}
    int fd() const { return fd_.get(); }
    bool pending() const { return !output_.empty(); }
    bool buffered() const { return !input_.empty(); }
    bool send(const Message& message);
    Progress flush();
    Progress receive(Message& message);
private:
    Fd fd_;
    bool read_worker_;
    std::string input_;
    std::string output_;
    std::size_t written_ = 0;
};

// Lookup never creates files. The worker alone creates and pins its listener.
class Directory {
public:
    bool open(bool create);
    std::vector<SessionId> candidates(bool& truncated) const;
    Fd connect(const SessionId& id, Deadline until) const;
    Fd listen(const SessionId& id);
    Fd accept(int listener) const;
    bool remove();
    ~Directory();
private:
    std::string socket_path(const std::string& name) const;
    bool private_socket(const std::string& name) const;
    Fd directory_;
    Fd inode_;
    std::string owned_name_;
};

enum class AudioMode : std::uint8_t { Off = 0, Opus = 1, Lossless = 2 };
enum class QualityMode : std::uint8_t { Auto = 0, Lossless = 1, Video = 2 };

struct LaunchOptions {
    protocol::LaunchRequest request;
    SessionTiming timing;
    std::string destination;
    SessionId id{};
    bool detach = false;
    bool show_damage = false;
    bool show_hud = false;
    bool mic = false;
    bool no_tray = false;
    bool custom_geometry = false;
    AudioMode audio = AudioMode::Off;
    QualityMode quality = QualityMode::Lossless;
    std::uint8_t renderer = 0; // 0=auto, 1=gpu, 2=cpu
    std::uint8_t scale_mode = 0; // 0=auto (reflow), 1=stretch (zoom)
    std::uint16_t reconnect_timeout = 0;
};

bool send_launch(int fd, const LaunchOptions& options, Deadline until);
bool receive_launch(int fd, LaunchOptions& options, Deadline until);
bool wait_fd(int fd, short events, Deadline until);
bool flush_until(Connection& connection, Deadline until);
bool receive_until(Connection& connection, Message& result, Deadline until);

}  // namespace xgshell::client
