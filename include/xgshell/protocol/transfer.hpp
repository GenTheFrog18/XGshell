#pragma once

#include "xgshell/protocol/wire.hpp"

#include <deque>
#include <map>
#include <memory>
#include <optional>

namespace xgshell::protocol {

// Copies share one charge. A decoder job can retain its copy through cancellation.
class Reservation {
public:
    explicit operator bool() const { return static_cast<bool>(charge_); }
    std::uint64_t bytes() const;

private:
    friend class ReservationPool;
    friend class TransferLedger;
    struct Charge;
    std::shared_ptr<const Charge> charge_;
};

class ReservationPool {
public:
    explicit ReservationPool(std::uint64_t capacity);
    Reservation reserve(std::uint64_t bytes) const;
    std::uint64_t used() const;
    std::uint64_t peak() const;
    bool owns(const Reservation& reservation) const;

private:
    friend struct Reservation::Charge;
    struct State;
    std::shared_ptr<State> state_;
};

enum class MediaKind : std::uint8_t { Full = 1, Region = 2, Cursor = 3 };
enum class MediaReason : std::uint16_t {
    None, Stale, Resource, Canceled, Timeout, Dependency, Decode, Unsupported,
};
enum class MediaOutcome : std::uint8_t { None, Accepted, Canceled, Rejected };

struct MediaOffer {
    std::uint64_t id = 0;
    MediaKind kind = MediaKind::Full;
    std::uint64_t source = 0; // Window lifetime ID or cursor shape ID.
    std::uint64_t epoch = 0;
    std::uint64_t generation = 0;
    std::uint64_t sequence = 0;
    std::uint64_t capture = 0;
    std::uint64_t request = 0;
    std::uint32_t encoded = 0;
    std::uint32_t decoded = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    MediaCodec codec = MediaCodec::Raw;
    bool compressed = false;
};

struct MediaControl {
    Opcode opcode;
    std::uint64_t id;
    std::uint32_t prefix = 0;
    MediaReason reason = MediaReason::None;
    MediaOutcome outcome = MediaOutcome::None;
};

struct TransferProgress {
    std::uint32_t complete;
    std::uint32_t credited;
    bool admitted;
    bool canceled;
    bool barrier;
};

// Only the connection owner mutates a ledger. Retained reservations can be
// released by worker threads. The pool must also charge active consumer owners.
class TransferLedger {
public:
    TransferLedger(Role local, Profile profile, std::uint64_t enabled, ReservationPool pool);
    TransferLedger(const TransferLedger&) = delete;
    TransferLedger& operator=(const TransferLedger&) = delete;

    // OFFER is validated and copied into the ledger before publication. The server
    // passes the reservation backing its immutable object. The client reserves
    // its assembly, output and any other overlapping owners before sending ADMIT.
    WireError offer(std::string_view payload, Reservation sender_object = {},
                    std::string sender_bytes = {});
    WireError reserve_receive(std::uint64_t id, std::uint64_t scratch_and_overlap,
                              const std::function<bool(const MediaOffer&)>& eligible);
    Reservation hold_object(std::uint64_t id) const;
    const MediaOffer* descriptor(std::uint64_t id) const;
    std::string_view offer_payload(std::uint64_t id) const;
    // Release after destroying local object buffers. The sender calls this
    // after writing its terminal barrier.
    WireError release_object(std::uint64_t id);

    WireError control(const MediaControl& message);
    WireError control(Opcode opcode, std::string_view payload);
    WireError cancel_send(std::uint64_t id);
    void forget_source(std::uint64_t source) noexcept;

    std::optional<ChunkPrefix> next_chunk(std::uint64_t id) const;
    std::optional<ChunkPrefix> next_ready_chunk(std::uint64_t after) const;
    WireError begin_chunk(ChunkPrefix chunk);
    WireError complete_chunk();
    // Receiver calls this only after copying to reserved assembly or discarding.
    WireError free_staging(std::uint64_t id, std::uint32_t prefix);
    bool discarding(std::uint64_t id) const;
    std::optional<TransferProgress> progress(std::uint64_t id) const;

    // The consumer owner supplies a separate charge for retained pixels and one
    // synchronous recheck-and-commit operation. Callbacks must not reenter the ledger.
    // The record stays fenced if the callback declines or cancellation won.
    WireError present(std::uint64_t id, const Reservation& consumer,
                      const std::function<bool(const MediaOffer&)>& commit);

    std::uint64_t available() const { return profile_.credit - (committed_ - returned_); }
    bool ready() const { return static_cast<bool>(staging_); }
    bool has_active() const { return !active_.empty(); }

private:
    friend class SessionCodec;
    struct Transfer {
        MediaOffer offer;
        Reservation object;
        std::string descriptor;
        std::string encoded;
        std::uint32_t complete = 0;
        std::uint32_t freed = 0;
        std::uint32_t credited = 0;
        bool admitted = false;
        bool canceled = false;
        std::optional<bool> consumer_result;
        std::optional<MediaReason> peer_cancel;
        std::optional<MediaControl> barrier;
    };
    struct Summary {
        MediaControl terminal;
        std::optional<MediaControl> barrier;
        std::optional<MediaReason> peer_cancel;
    };

    WireError apply(Transfer& transfer, const MediaControl& message);
    WireError duplicate(const MediaControl& message);
    void retire(std::map<std::uint64_t, Transfer>::iterator item, const MediaControl& terminal);

    Role local_;
    Profile profile_;
    std::uint64_t enabled_;
    ReservationPool pool_;
    Reservation staging_;
    std::map<std::uint64_t, Transfer> active_;
    std::deque<Summary> recent_;
    std::map<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>> accepted_full_;
    std::uint64_t newest_ = 0;
    std::uint64_t committed_ = 0;
    std::uint64_t returned_ = 0;
    std::optional<ChunkPrefix> selected_;
};

std::string payload_for(const MediaControl& message);

}  // namespace xgshell::protocol
