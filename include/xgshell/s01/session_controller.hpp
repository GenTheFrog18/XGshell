#pragma once

#include "xgshell/s01/ssh_transport.hpp"

#include <deque>

namespace xgshell::s01 {

struct SessionTiming {
    using Duration = std::chrono::milliseconds;
    Duration bootstrap{60000};
    Duration ssh_start{15000};
    Duration display_start{15000};
    Duration first_content{45000};
    Duration ping_interval{15000};
    Duration pong_deadline{60000};
    Duration grace{3000};
    Duration shutdown{25000};
    bool wait_forever = false;
};

enum class SessionFailure { None, Bootstrap, Protocol, Transport, PeerTimeout, DisplayTimeout,
                            FirstContentTimeout, ShutdownTimeout, Remote, Resource, Local, Cleanup };
enum class RemoteExitKind : std::uint16_t { Normal = 1, Stopped = 2, Failure = 3 };

struct RemoteExit {
    RemoteExitKind kind;
    int result; // Negative for a signal, otherwise the exact exit code.
    bool cleanup_complete;
};

// Single-threaded non-blocking protocol state machine using steady_clock deadlines.
class SessionController {
public:
    SessionController(protocol::Role role, Deadline now, SessionTiming timing = {},
                      std::optional<protocol::LaunchRequest> launch = std::nullopt,
                      protocol::Hello capabilities = {});

    void receive(std::string_view bytes, Deadline now);
    void tick(Deadline now);
    void transport_lost(bool can_report, Deadline now);
    std::string_view outgoing() const;
    std::size_t outgoing_batch(std::string_view* parts, std::size_t max_parts) const;
    bool can_batch_control() const noexcept {
        return selected_media_.empty() && output_.size() < 16 && queued_bytes_ < 65536;
    }
    void written(std::size_t bytes, Deadline now);
    void written_batch(std::size_t bytes, Deadline now);
    const std::optional<protocol::LaunchRequest>& launch() const { return launch_; }

    bool report_stage(unsigned stage, Deadline now);
    // The local presentation owner calls this only after accepting a qualifying image.
    bool first_content_accepted(Deadline now);
    bool request_stop(unsigned reason, Deadline now);
    void report_error(std::uint16_t stage, std::uint16_t code, Deadline now);
    void report_exit(RemoteExit result, Deadline now);
    // Configure before handshake so control frames stay ahead of new chunks while active chunks finish whole.
    void enable_media(protocol::ReservationPool pool, protocol::FrameSink sink = {});
    const std::optional<protocol::Selection>& selection() const { return codec_.selection(); }
    protocol::TransferLedger* transfers() { return codec_.transfers(); }
    bool publish(protocol::Opcode opcode, std::string_view payload, Deadline now);
    bool offer(std::string_view descriptor, protocol::Reservation charge, std::string bytes, Deadline now);
    bool media_control(const protocol::MediaControl& control, Deadline now);
    bool select_media(std::uint64_t id, Deadline now);
    bool schedule_media(Deadline now);
    void media_failure(std::uint16_t code, Deadline now);
    std::uint64_t next_request() const { return last_request_ + 1; }
    bool request(protocol::Opcode opcode, std::string_view body);
    bool send_optional(protocol::Opcode opcode, std::string_view payload);
    bool send_resume_request(const protocol::ParsedResumeRequest& request);
    bool report_resume_ack(bool ok, std::uint16_t code, Deadline now);
    bool adopt_resumed(const protocol::Selection& selected, protocol::ReservationPool pool,
                       protocol::FrameSink sink, Deadline now);
    const std::optional<protocol::ParsedResumeRequest>& resume_request() const { return resume_req_; }
    bool resumed() const { return resumed_; }

    struct Traffic {
        std::uint64_t received = 0, sent = 0;
        std::uint64_t challenges = 0, replies = 0, timeouts = 0;
        Deadline::duration last_round_trip{};
    };
    const Traffic& traffic() const { return traffic_; }

    unsigned stage() const { return stage_; }
    bool started() const { return first_content_; }
    bool stopping() const { return stop_due_.has_value() || failure_ != SessionFailure::None; }
    bool ended() const { return ended_; }
    SessionFailure failure() const { return failure_; }
    const std::optional<PeerError>& peer_error() const { return peer_error_; }
    const std::optional<RemoteExit>& exit() const { return exit_; }
    const std::optional<bool>& local_cleanup_complete() const { return local_cleanup_; }
    std::uint64_t stop_request() const { return stop_request_; }

private:
    struct Pending {
        protocol::Opcode opcode;
        std::string frame;
        std::size_t written = 0;
        std::uint64_t release_on_write = 0;
    };
    struct Challenge { std::uint64_t id; std::uint64_t nonce; Deadline due; bool published = false; };

    bool queue(protocol::Opcode opcode, std::string frame, protocol::WireError error, std::uint64_t release = 0);
    bool send(protocol::Opcode opcode, std::string_view payload);
    protocol::WireError handle(const protocol::Header& header, std::string_view payload, Deadline now);
    void arm_peer(Deadline now);
    void fail(SessionFailure reason, bool can_report, Deadline now, std::uint16_t wire_code = 0);
    void arm_stop(Deadline now);
    void after_input(Deadline now);
    void count_windows(unsigned count, Deadline now);

    Traffic traffic_;
    protocol::Role role_;
    SessionTiming timing_;
    protocol::SessionCodec codec_;
    std::optional<protocol::LaunchRequest> launch_;
    std::optional<protocol::ParsedResumeRequest> resume_req_;
    bool resumed_ = false;
    bool resume_client_ = false;
    std::deque<Pending> output_;
    std::size_t queued_bytes_ = 0;
    std::string_view selected_media_;
    std::uint64_t last_media_turn_ = 0;
    std::optional<protocol::ReservationPool> media_pool_;
    protocol::FrameSink media_sink_;
    Deadline bootstrap_due_;
    std::optional<Deadline> startup_due_, ping_due_, stop_due_, grace_due_;
    std::optional<Challenge> challenge_;
    std::optional<PeerError> peer_error_;
    std::optional<RemoteExit> exit_;
    std::optional<bool> local_cleanup_;
    std::uint64_t serial_ = 0, peer_serial_ = 0, stop_request_ = 0;
    std::uint64_t last_request_ = 0;
    unsigned stage_ = 0;
    bool launch_written_ = false, first_content_ = false, positive_count_ = false, ended_ = false;
    SessionFailure failure_ = SessionFailure::None;
    friend void advance_client(SshChannel&, SessionController&, Deadline);
};

// Drains ready client SSH I/O without blocking and reaps SSH on session end.
void advance_client(SshChannel& channel, SessionController& controller, Deadline now);

int run_controlled_stdio_session(SessionTiming timing = {}, bool graphics = false);
int run_readiness_probe(const char* mode);
int run_capture_source();

}  // namespace xgshell::s01
