#include "xgshell/protocol/transfer.hpp"

#include "bytes.hpp"

#include <algorithm>
#include <limits>
#include <mutex>
#include <utility>

namespace xgshell::protocol {

struct ReservationPool::State {
    explicit State(std::uint64_t limit) : capacity(limit) {}
    std::mutex mutex;
    const std::uint64_t capacity;
    std::uint64_t used = 0, peak = 0;
};

struct Reservation::Charge {
    explicit Charge(std::shared_ptr<ReservationPool::State> pool) : state(std::move(pool)) {}
    ~Charge() {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->used -= bytes;
    }
    std::shared_ptr<ReservationPool::State> state;
    std::uint64_t bytes = 0;
};

std::uint64_t Reservation::bytes() const { return charge_ ? charge_->bytes : 0; }

ReservationPool::ReservationPool(std::uint64_t capacity) : state_(std::make_shared<State>(capacity)) {}

Reservation ReservationPool::reserve(std::uint64_t bytes) const {
    if (bytes == 0) return {};
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (bytes > state_->capacity - state_->used) return {};
        state_->used += bytes;
        state_->peak = std::max(state_->peak, state_->used);
    }
    try {
        auto charge = std::make_shared<Reservation::Charge>(state_);
        charge->bytes = bytes;
        Reservation result;
        result.charge_ = std::move(charge);
        return result;
    } catch (...) {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->used -= bytes;
        throw;
    }
}

std::uint64_t ReservationPool::capacity() const { return state_->capacity; }

std::uint64_t ReservationPool::available() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->capacity - state_->used;
}

std::uint64_t ReservationPool::used() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->used;
}

std::uint64_t ReservationPool::peak() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->peak;
}

bool ReservationPool::owns(const Reservation& reservation) const {
    return reservation && reservation.charge_->state == state_;
}

namespace {

MediaOffer read_offer(std::string_view payload) {
    Reader reader(payload);
    MediaOffer offer;
    offer.id = reader.u64();
    offer.kind = static_cast<MediaKind>(reader.u8());
    offer.codec = static_cast<MediaCodec>(reader.u8());
    offer.compressed = offer.codec != MediaCodec::Raw;
    reader.u16();
    offer.encoded = reader.u32();
    offer.decoded = reader.u32();
    offer.source = reader.u64();
    if (offer.kind != MediaKind::Cursor) {
        offer.epoch = reader.u64();
        offer.generation = reader.u64();
        offer.sequence = reader.u64();
    }
    offer.capture = reader.u64();
    if (offer.kind == MediaKind::Full) offer.request = reader.u64();
    offer.width = reader.u32();
    offer.height = reader.u32();
    return offer;
}

bool same_source(const MediaOffer& left, const MediaOffer& right) {
    if (left.kind == MediaKind::Cursor || right.kind == MediaKind::Cursor) {
        return left.kind == right.kind;
    }
    return left.source == right.source;
}

bool same_control(const MediaControl& a, const MediaControl& b) {
    return a.opcode == b.opcode && a.id == b.id && a.prefix == b.prefix &&
           a.reason == b.reason && a.outcome == b.outcome;
}

bool has_prefix(Opcode opcode) {
    return opcode == Opcode::End || opcode == Opcode::Abort || opcode == Opcode::CreditReturn ||
           opcode == Opcode::Settled;
}

bool has_reason(Opcode opcode) {
    return opcode == Opcode::Reject || opcode == Opcode::Cancel || opcode == Opcode::Abort ||
           opcode == Opcode::Settled;
}

bool is_control(Opcode opcode) {
    return opcode == Opcode::Admit || has_reason(opcode) || has_prefix(opcode);
}

bool valid_message(const MediaControl& m) {
    if (!is_control(m.opcode) || m.id == 0 || (!has_prefix(m.opcode) && m.prefix != 0)) return false;
    if ((m.opcode == Opcode::End || m.opcode == Opcode::CreditReturn) && m.prefix == 0) return false;
    if (m.opcode == Opcode::Settled) {
        if (m.outcome == MediaOutcome::Accepted) return m.reason == MediaReason::None;
        if (m.outcome != MediaOutcome::Canceled && m.outcome != MediaOutcome::Rejected) return false;
    } else if (m.outcome != MediaOutcome::None) {
        return false;
    }
    return has_reason(m.opcode)
        ? m.reason >= MediaReason::Stale && m.reason <= MediaReason::Unsupported
        : m.reason == MediaReason::None;
}

}  // namespace

std::string payload_for(const MediaControl& message) {
    std::string bytes;
    append(bytes, message.id);
    if (has_prefix(message.opcode)) append(bytes, message.prefix);
    if (message.opcode == Opcode::Settled) append(bytes, static_cast<std::uint8_t>(message.outcome));
    if (has_reason(message.opcode)) append(bytes, static_cast<std::uint16_t>(message.reason));
    return bytes;
}

TransferLedger::TransferLedger(Role local, Profile profile, std::uint64_t enabled, ReservationPool pool)
    : local_(local), profile_(profile), enabled_(enabled), pool_(std::move(pool)) {
    if (!valid_profile(profile_)) return;
    // Server charges one scratch plus selected chunk while client charges its credit window.
    const auto staging = local_ == Role::Server
        ? 2U * (profile_.chunk + chunk_prefix_size + header_size) : profile_.credit;
    staging_ = pool_.reserve(staging);
}

WireError TransferLedger::offer(std::string_view payload, Reservation sender_object,
                                std::string sender_bytes) {
    if (!ready()) return WireError::TransferResource;
    const auto error = validate_offer_payload(payload, profile_, enabled_);
    if (error != WireError::None) return error;
    const auto offer = read_offer(payload);
    if (offer.id <= newest_) return WireError::TransferState;
    const bool allow_pipelined = (enabled_ & pipelined_regions_capability) != 0;
    const auto base = accepted_full_.find(offer.source);
    const bool full_ready = base != accepted_full_.end() &&
        base->second.first == offer.epoch && base->second.second == offer.generation;
    const bool fast_push = allow_pipelined && (enabled_ & fast_small_push_capability) != 0 &&
        offer.kind == MediaKind::Region && full_ready &&
        offer.encoded > 0 && offer.encoded <= std::min(fast_small_push_max_encoded, profile_.chunk) &&
        offer.decoded > 0 && offer.decoded <= fast_small_push_max_decoded;
    std::size_t pending = 0;
    std::size_t admitted_count = 0;
    std::size_t same_source_active = 0;
    for (const auto& item : active_) {
        if (!item.second.admitted) ++pending;
        else ++admitted_count;
        if (!same_source(item.second.offer, offer)) continue;
        if (!allow_pipelined || offer.kind != MediaKind::Region) return WireError::TransferState;
        const auto& prev = item.second.offer;
        if (!full_ready || prev.kind != MediaKind::Region || prev.epoch != offer.epoch ||
            prev.generation != offer.generation || prev.sequence >= offer.sequence ||
            item.second.canceled) {
            return WireError::TransferState;
        }
        ++same_source_active;
    }
    if (same_source_active >= profile_.slots) return WireError::TransferResource;
    if (fast_push && admitted_count >= profile_.slots) return WireError::TransferResource;
    if ((!fast_push && pending >= profile_.offers) || active_.size() >= profile_.transfers) {
        return WireError::TransferResource;
    }
    if (local_ == Role::Server && (!pool_.owns(sender_object) || sender_object.bytes() < sender_bytes.capacity() ||
                                  sender_bytes.size() != offer.encoded)) {
        return WireError::TransferResource;
    }
    if (local_ == Role::Client && (sender_object || !sender_bytes.empty())) return WireError::TransferState;
    Transfer transfer;
    transfer.offer = offer;
    transfer.descriptor = payload;
    transfer.encoded = std::move(sender_bytes);
    transfer.object = std::move(sender_object);
    if (fast_push) {
        if (local_ == Role::Client) {
            const auto objects = static_cast<std::uint64_t>(offer.encoded) + offer.decoded;
            transfer.object = pool_.reserve(objects);
            if (!transfer.object) return WireError::TransferResource;
        }
        transfer.admitted = true;
    }
    active_.emplace(offer.id, std::move(transfer));
    newest_ = offer.id;
    return WireError::None;
}

WireError TransferLedger::reserve_receive(std::uint64_t id, std::uint64_t scratch_and_overlap,
                                          const std::function<bool(const MediaOffer&)>& eligible) {
    const auto item = active_.find(id);
    if (local_ != Role::Client || item == active_.end()) return WireError::TransferState;
    auto& transfer = item->second;
    if (transfer.admitted || transfer.object || !eligible || !eligible(transfer.offer)) {
        return WireError::TransferState;
    }
    const auto objects = static_cast<std::uint64_t>(transfer.offer.encoded) + transfer.offer.decoded;
    if (scratch_and_overlap > std::numeric_limits<std::uint64_t>::max() - objects) {
        return WireError::TransferResource;
    }
    transfer.object = pool_.reserve(objects + scratch_and_overlap);
    return transfer.object ? WireError::None : WireError::TransferResource;
}

Reservation TransferLedger::hold_object(std::uint64_t id) const {
    const auto item = active_.find(id);
    return item == active_.end() ? Reservation{} : item->second.object;
}

const MediaOffer* TransferLedger::descriptor(std::uint64_t id) const {
    const auto item = active_.find(id);
    return item == active_.end() ? nullptr : &item->second.offer;
}

std::string_view TransferLedger::offer_payload(std::uint64_t id) const {
    const auto item = active_.find(id);
    return item == active_.end() ? std::string_view{} : item->second.descriptor;
}

WireError TransferLedger::release_object(std::uint64_t id) {
    const auto item = active_.find(id);
    if (item == active_.end()) return WireError::TransferState;
    auto& transfer = item->second;
    if (transfer.admitted && !transfer.barrier) return WireError::TransferState;
    if (local_ == Role::Server && !transfer.admitted) return WireError::TransferState;
    if (transfer.object && transfer.object.charge_.use_count() != 1) return WireError::TransferResource;
    std::string{}.swap(transfer.encoded);
    transfer.object = {};
    return WireError::None;
}

WireError TransferLedger::cancel_send(std::uint64_t id) {
    const auto item = active_.find(id);
    if (local_ != Role::Server || item == active_.end() || item->second.barrier) {
        return WireError::TransferState;
    }
    item->second.canceled = true;
    return WireError::None;
}

void TransferLedger::forget_source(std::uint64_t source) noexcept {
    accepted_full_.erase(source);
}

std::optional<ChunkPrefix> TransferLedger::next_chunk(std::uint64_t id) const {
    const auto item = active_.find(id);
    if (local_ != Role::Server || item == active_.end() || selected_) return std::nullopt;
    const auto& transfer = item->second;
    if (!transfer.admitted || transfer.canceled || transfer.barrier) return std::nullopt;
    const auto remaining = transfer.offer.encoded - transfer.complete;
    const auto bytes = std::min({available(), static_cast<std::uint64_t>(remaining),
                                static_cast<std::uint64_t>(profile_.chunk)});
    if (bytes == 0) return std::nullopt;
    return ChunkPrefix{id, transfer.complete, static_cast<std::uint32_t>(bytes)};
}

std::optional<ChunkPrefix> TransferLedger::next_ready_chunk(std::uint64_t after) const {
    if (local_ != Role::Server || active_.empty() || selected_ || !available()) return {};
    // IDs are monotonic. Start after the previous turn even if it retired.
    auto item = active_.upper_bound(after);
    for (auto remaining = active_.size(); remaining; --remaining) {
        if (item == active_.end()) item = active_.begin();
        if (auto chunk = next_chunk(item->first)) return chunk;
        ++item;
    }
    return {};
}

WireError TransferLedger::begin_chunk(ChunkPrefix chunk) {
    const auto item = active_.find(chunk.transfer);
    if (item == active_.end() || !item->second.admitted || !item->second.object) {
        return WireError::MediaNotAdmitted;
    }
    const auto& transfer = item->second;
    if (selected_ || transfer.barrier || (local_ == Role::Server && transfer.canceled)) {
        return WireError::TransferState;
    }
    if (chunk.offset != transfer.complete || chunk.bytes == 0 || chunk.bytes > profile_.chunk ||
        chunk.bytes > transfer.offer.encoded - transfer.complete || chunk.bytes > available() ||
        chunk.bytes > std::numeric_limits<std::uint64_t>::max() - committed_) {
        return WireError::TransferCredit;
    }
    committed_ += chunk.bytes;
    selected_ = chunk;
    return WireError::None;
}

WireError TransferLedger::complete_chunk() {
    if (!selected_) return WireError::TransferState;
    active_.at(selected_->transfer).complete += selected_->bytes;
    selected_.reset();
    return WireError::None;
}

WireError TransferLedger::free_staging(std::uint64_t id, std::uint32_t prefix) {
    const auto item = active_.find(id);
    if (local_ != Role::Client || item == active_.end() || !item->second.admitted) {
        return WireError::TransferState;
    }
    auto& transfer = item->second;
    if (prefix > transfer.complete) return WireError::TransferCredit;
    transfer.freed = std::max(prefix, transfer.freed);
    return WireError::None;
}

bool TransferLedger::discarding(std::uint64_t id) const {
    const auto item = active_.find(id);
    return item != active_.end() && item->second.canceled;
}

std::optional<TransferProgress> TransferLedger::progress(std::uint64_t id) const {
    const auto found = active_.find(id);
    if (found == active_.end()) return {};
    const auto& transfer = found->second;
    return TransferProgress{transfer.complete, transfer.credited, transfer.admitted,
                            transfer.canceled, transfer.barrier.has_value()};
}

WireError TransferLedger::present(std::uint64_t id, const Reservation& consumer,
                                  const std::function<bool(const MediaOffer&)>& commit) {
    const auto item = active_.find(id);
    if (local_ != Role::Client || item == active_.end()) return WireError::TransferState;
    auto& transfer = item->second;
    if (!transfer.barrier || transfer.barrier->opcode != Opcode::End || transfer.canceled ||
        transfer.consumer_result || !transfer.object || transfer.freed != transfer.complete || !commit) {
        return WireError::TransferState;
    }
    if (!pool_.owns(consumer) || consumer.charge_ == transfer.object.charge_ ||
        consumer.bytes() < transfer.offer.decoded) return WireError::TransferResource;
    transfer.consumer_result = commit(transfer.offer);
    return *transfer.consumer_result ? WireError::None : WireError::TransferState;
}

WireError TransferLedger::control(Opcode opcode, std::string_view payload) {
    Reader reader(payload);
    MediaControl message{opcode, reader.u64()};
    if (has_prefix(opcode)) message.prefix = reader.u32();
    if (opcode == Opcode::Settled) message.outcome = static_cast<MediaOutcome>(reader.u8());
    if (has_reason(opcode)) message.reason = static_cast<MediaReason>(reader.u16());
    return reader.done() ? control(message) : WireError::InvalidPayload;
}

WireError TransferLedger::control(const MediaControl& message) {
    if (!valid_message(message)) return WireError::InvalidPayload;
    const auto item = active_.find(message.id);
    if (item == active_.end()) return duplicate(message);
    const auto error = apply(item->second, message);
    if (error != WireError::None) return error;
    if (message.opcode == Opcode::Reject || message.opcode == Opcode::Settled) retire(item, message);
    return WireError::None;
}

WireError TransferLedger::apply(Transfer& transfer, const MediaControl& message) {
    const auto prefix = message.prefix;
    switch (message.opcode) {
    case Opcode::Admit: {
        if (transfer.admitted || !transfer.object) return WireError::TransferState;
        const auto admitted = std::count_if(active_.begin(), active_.end(),
            [](const auto& item) { return item.second.admitted; });
        if (admitted >= profile_.slots) return WireError::TransferResource;
        transfer.admitted = true;
        return WireError::None;
    }
    case Opcode::Reject:
        return transfer.admitted ? WireError::TransferState : WireError::None;
    case Opcode::Cancel:
        if (!transfer.admitted || transfer.consumer_result.value_or(false)) return WireError::TransferState;
        if (transfer.peer_cancel && *transfer.peer_cancel != message.reason) return WireError::TransferState;
        transfer.canceled = true;
        transfer.peer_cancel = message.reason;
        return WireError::None;
    case Opcode::End:
    case Opcode::Abort:
        if (transfer.barrier) {
            return same_control(*transfer.barrier, message) ? WireError::None : WireError::TransferState;
        }
        if (!transfer.admitted || (selected_ && selected_->transfer == message.id) ||
            (local_ == Role::Server && transfer.canceled && message.opcode == Opcode::End)) {
            return WireError::TransferState;
        }
        if (prefix != transfer.complete || (message.opcode == Opcode::End && prefix != transfer.offer.encoded)) {
            return WireError::TransferCredit;
        }
        transfer.barrier = message;
        if (message.opcode == Opcode::Abort) transfer.canceled = true;
        return WireError::None;
    case Opcode::CreditReturn: {
        if (!transfer.admitted) return WireError::TransferState;
        const auto released = local_ == Role::Server ? transfer.complete : transfer.freed;
        if (prefix > released) return WireError::TransferCredit;
        if (prefix <= transfer.credited) return WireError::None;
        const auto increase = prefix - transfer.credited;
        if (increase > committed_ - returned_) return WireError::TransferCredit;
        returned_ += increase;
        transfer.credited = prefix;
        return WireError::None;
    }
    case Opcode::Settled:
        if (!transfer.barrier) return WireError::TransferState;
        if (prefix != transfer.barrier->prefix || prefix != transfer.credited) return WireError::TransferCredit;
        if (transfer.object) return WireError::TransferResource;
        if (message.outcome == MediaOutcome::Accepted &&
            (transfer.barrier->opcode != Opcode::End || transfer.canceled ||
             (local_ == Role::Client && !transfer.consumer_result.value_or(false)))) return WireError::TransferState;
        if (message.outcome == MediaOutcome::Rejected && transfer.barrier->opcode != Opcode::End) {
            return WireError::TransferState;
        }
        if (message.outcome == MediaOutcome::Canceled && !transfer.canceled) return WireError::TransferState;
        if (transfer.consumer_result.value_or(false) && message.outcome != MediaOutcome::Accepted) {
            return WireError::TransferState;
        }
        return WireError::None;
    default:
        return WireError::InvalidPayload;
    }
}

WireError TransferLedger::duplicate(const MediaControl& message) {
    for (auto& saved : recent_) {
        if (saved.terminal.id != message.id) continue;
        if (same_control(saved.terminal, message) || (saved.barrier && same_control(*saved.barrier, message))) {
            return WireError::None;
        }
        if (saved.barrier && message.opcode == Opcode::CreditReturn && message.prefix <= saved.barrier->prefix) {
            return WireError::None;
        }
        if (saved.barrier && message.opcode == Opcode::Cancel &&
            (!saved.peer_cancel || saved.peer_cancel == message.reason)) {
            saved.peer_cancel = message.reason;
            return WireError::None;
        }
        break;
    }
    return WireError::TransferState;
}

void TransferLedger::retire(std::map<std::uint64_t, Transfer>::iterator item, const MediaControl& terminal) {
    const auto& offer = item->second.offer;
    if (offer.kind == MediaKind::Full) {
        if (terminal.opcode == Opcode::Settled && terminal.outcome == MediaOutcome::Accepted) {
            const std::size_t cap = static_cast<std::size_t>(profile_.managed) + profile_.ephemeral + 32U;
            if (accepted_full_.size() >= cap && !accepted_full_.count(offer.source)) {
                accepted_full_.erase(accepted_full_.begin());
            }
            accepted_full_[offer.source] = {offer.epoch, offer.generation};
        } else {
            const auto found = accepted_full_.find(offer.source);
            if (found != accepted_full_.end() && found->second.first == offer.epoch &&
                found->second.second == offer.generation) {
                accepted_full_.erase(found);
            }
        }
    }
    if (recent_.size() == profile_.transfers) recent_.pop_front();
    recent_.push_back({terminal, item->second.barrier, item->second.peer_cancel});
    active_.erase(item);
}

}  // namespace xgshell::protocol
