#include "xgshell/protocol/session_codec.hpp"

#include "bytes.hpp"

#include <algorithm>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <utility>

namespace {

using namespace xgshell::protocol;

void require(bool ok, const char* context) {
    if (!ok) throw std::runtime_error(context);
}

void expect(WireError actual, WireError expected, const char* context) {
    if (actual != expected) {
        throw std::runtime_error(std::string(context) + ": expected " + describe(expected) +
                                 ", got " + describe(actual));
    }
}

void ok(WireError actual, const char* context) {
    expect(actual, WireError::None, context);
}

std::string full_offer(std::uint64_t id, std::uint64_t generation, std::uint32_t width,
                       std::uint32_t height, std::uint64_t source = 1) {
    const auto size = width * height * 4;
    std::string payload;
    append(payload, id);
    append(payload, std::uint8_t{1});
    append(payload, std::uint8_t{0});
    append(payload, std::uint16_t{0});
    append(payload, size);
    append(payload, size);
    append(payload, source);
    append(payload, std::uint64_t{1});
    append(payload, generation);
    append(payload, std::uint64_t{0});
    append(payload, generation);
    append(payload, std::uint64_t{0});
    append(payload, width);
    append(payload, height);
    append(payload, width * 4);
    append(payload, std::uint8_t{2});
    return payload;
}

std::string region_offer(std::uint64_t id, std::uint64_t generation, std::uint64_t sequence,
                         std::uint32_t width, std::uint32_t height, std::uint64_t source = 1) {
    const auto size = width * height * 4;
    std::string payload;
    append(payload, id);
    append(payload, std::uint8_t{2});
    append(payload, std::uint8_t{0});
    append(payload, std::uint16_t{0});
    append(payload, size);
    append(payload, size);
    append(payload, source);
    append(payload, std::uint64_t{1});
    append(payload, generation);
    append(payload, sequence);
    append(payload, generation + sequence);
    append(payload, width);
    append(payload, height);
    append(payload, std::uint8_t{2});
    append(payload, std::uint16_t{1});
    append(payload, std::uint32_t{0});
    append(payload, std::uint32_t{0});
    append(payload, width);
    append(payload, height);
    append(payload, width * 4);
    return payload;
}

Profile small_profile() {
    auto profile = reference_profile;
    profile.credit = profile.chunk = 4;
    profile.offers = 2;
    profile.transfers = 2;
    return profile;
}

struct Peers {
    ReservationPool sender_pool;
    ReservationPool receiver_pool;
    SessionCodec server;
    SessionCodec client;

    explicit Peers(Profile profile, std::uint64_t capacity = 1024, std::uint64_t caps = core_capabilities)
        : sender_pool(capacity), receiver_pool(capacity),
          server(Role::Server, {core_capabilities, caps, profile}),
          client(Role::Client, {core_capabilities, caps, profile}) {
        std::string bytes;
        ok(server.send_hello(bytes), "send HELLO");
        ok(client.receive(bytes), "receive HELLO");
        ok(client.send_selection(bytes), "send SELECT");
        ok(server.receive(bytes), "receive SELECT");
        ok(server.send_ack(bytes), "send ACK");
        ok(client.receive(bytes), "receive ACK");
        ok(server.enable_transfers(sender_pool), "enable sender ledger");
        ok(client.enable_transfers(receiver_pool), "enable receiver ledger");
        LaunchRequest launch;
        launch.request = 1;
        launch.width = launch.height = 1;
        launch.executable = "fixture";
        ok(client.send(Opcode::Launch, payload_for(launch), bytes), "send LAUNCH");
        ok(server.receive(bytes), "receive LAUNCH");
        for (std::uint16_t stage = 3; stage <= 5; ++stage) {
            std::string stage_payload;
            append(stage_payload, launch.request);
            append(stage_payload, stage);
            append(stage_payload, std::uint16_t{0});
            ok(server.send(Opcode::Stage, stage_payload, bytes), "send STAGE");
            ok(client.receive(bytes), "receive STAGE");
        }
    }

    TransferLedger& tx() { return *server.transfers(); }
    TransferLedger& rx() { return *client.transfers(); }

    void offer(std::uint64_t id, std::uint64_t generation, std::uint32_t width, std::uint32_t height) {
        auto descriptor = full_offer(id, generation, width, height);
        auto charge = sender_pool.reserve(std::max<std::size_t>(width * height * 4, std::string{}.capacity()));
        require(static_cast<bool>(charge), "reserve before allocating sender pixels");
        std::string image(width * height * 4, '\x21');
        std::string frame;
        ok(server.send_offer(descriptor, std::move(charge), std::move(image), frame), "publish OFFER");
        ok(client.receive(frame), "receive OFFER");
        require(rx().offer_payload(id) == descriptor, "immutable descriptor retained");
    }

    void from_client(const MediaControl& message) {
        std::string frame;
        ok(client.send_transfer(message, frame), "send receiver transfer control");
        ok(server.receive(frame), "receive receiver transfer control");
    }

    void from_server(const MediaControl& message) {
        std::string frame;
        ok(server.send_transfer(message, frame), "send sender transfer control");
        ok(client.receive(frame), "receive sender transfer control");
    }

    void admit(std::uint64_t id, std::uint64_t generation) {
        ok(rx().reserve_receive(id, 0, [=](const MediaOffer& offer) {
            return offer.source == 1 && offer.epoch == 1 && offer.generation == generation;
        }), "reserve independently validated receiver ownership");
        from_client({Opcode::Admit, id});
    }
};

struct Assembly {
    explicit Assembly(std::size_t bytes) : pixels(bytes, '\0') {}
    std::string pixels;
    std::size_t copied = 0;

    FrameSink callbacks() {
        FrameSink sink;
        sink.begin_chunk = [&](const ChunkPrefix& chunk) {
            require(chunk.offset == copied && chunk.bytes <= pixels.size() - copied, "assembly range");
            return WireError::None;
        };
        sink.chunk_data = [&](std::string_view bytes, bool) {
            require(bytes.size() <= pixels.size() - copied, "assembly overflow");
            std::copy(bytes.begin(), bytes.end(), pixels.begin() + copied);
            copied += bytes.size();
            return WireError::None;
        };
        return sink;
    }
};

void transfer_full(Peers& peers, std::uint64_t id, std::uint64_t generation,
                   std::uint32_t width, std::uint32_t height, std::uint32_t window) {
    const auto size = width * height * 4;
    const auto sender_fixed = peers.sender_pool.used();
    const auto receiver_fixed = peers.receiver_pool.used();
    peers.offer(id, generation, width, height);
    require(!peers.tx().next_chunk(id), "no data before ADMIT");
    peers.admit(id, generation);
    auto consumer = peers.receiver_pool.reserve(size);
    require(static_cast<bool>(consumer), "reserve positive legal retained surface");
    std::string retained;
    std::string frame;
    std::uint32_t returned = 0;
    bool exhausted_window = false;
    {
        Assembly assembly(size);
        const auto callbacks = assembly.callbacks();
        while (assembly.copied < size) {
            const auto next = peers.tx().next_chunk(id);
            require(next && next->offset == assembly.copied, "legal object cannot stall before window fills");
            std::string_view selected;
            ok(peers.server.select_chunk(id, selected), "select bounded chunk");
            const auto half = selected.size() / 2;
            ok(peers.client.receive(selected.substr(0, half), callbacks), "first frame fragment");
            ok(peers.client.receive(selected.substr(half), callbacks), "second frame fragment");
            ok(peers.server.chunk_written(), "writer completed whole selected frame");
            if (peers.tx().available() == 0) {
                exhausted_window = true;
                require(!peers.tx().next_chunk(id), "zero credit prevents another media frame");
                std::string ping;
                append(ping, std::uint64_t{1});
                append(ping, std::uint64_t{2});
                ok(peers.server.send(Opcode::Ping, ping, frame), "PING at zero credit");
                ok(peers.client.receive(frame), "receive zero-credit PING");
                ok(peers.client.send(Opcode::Pong, ping, frame), "PONG at zero credit");
                ok(peers.server.receive(frame), "receive zero-credit PONG");
            } else if (assembly.copied < size) {
                continue;
            }
            const auto prefix = static_cast<std::uint32_t>(assembly.copied);
            peers.from_client({Opcode::CreditReturn, id, prefix});
            if (returned != 0) peers.from_client({Opcode::CreditReturn, id, returned});
            require(peers.tx().available() == window && peers.rx().available() == window,
                    "prefix advance recycled exact credit once");
            returned = prefix;
        }
        require(exhausted_window, "object did not exercise rolling credit");
        peers.from_server({Opcode::End, id, size});
        ok(peers.tx().release_object(id), "release sender bytes after terminal barrier");
        ok(peers.rx().present(id, consumer, [&](const MediaOffer& offer) {
            if (offer.generation != generation || offer.width != width || offer.height != height) return false;
            if (!std::all_of(assembly.pixels.begin(), assembly.pixels.end(), [](char pixel) {
                    return pixel == '\x21';
                })) return false;
            retained = std::move(assembly.pixels);
            return true;
        }), "fresh baseline accepted with exact fixture bytes");
    }
    ok(peers.rx().release_object(id), "release transferred object after final acceptance");
    const MediaControl done{Opcode::Settled, id, size, MediaReason::None, MediaOutcome::Accepted};
    peers.from_client(done);
    peers.from_server({Opcode::End, id, size});
    peers.from_client(done);
    require(peers.sender_pool.used() == sender_fixed, "sender leaks beyond fixed writer reservation");
    require(peers.receiver_pool.used() == receiver_fixed + size, "retained consumer remains charged");
    require(retained.size() == size, "retained consumer kept the actual accepted pixels");
    std::string{}.swap(retained);
    consumer = {};
    require(peers.receiver_pool.used() == receiver_fixed, "consumer charge reclaimed on owner release");
}

void cancellation_and_recovery() {
    Peers peers(small_profile());
    peers.offer(1, 1, 3, 1);
    peers.admit(1, 1);
    auto worker = peers.rx().hold_object(1);
    std::string_view frame;
    std::string control;
    ok(peers.server.select_chunk(1, frame), "select chunk before cancellation");
    expect(peers.tx().control({Opcode::CreditReturn, 1, 4}), WireError::TransferCredit,
           "cannot credit selected bytes before complete write");
    expect(peers.server.send_transfer({Opcode::End, 1, 12}, control), WireError::InvalidState,
           "terminal barrier cannot overtake a selected frame");
    unsigned copied = 0;
    FrameSink sink;
    sink.begin_chunk = [](const ChunkPrefix&) { return WireError::None; };
    sink.chunk_data = [&](std::string_view bytes, bool) {
        copied += bytes.size();
        return WireError::None;
    };
    const auto split = header_size + chunk_prefix_size + 1;
    ok(peers.client.receive(frame.substr(0, split), sink), "receive one payload byte");
    peers.from_client({Opcode::Cancel, 1, 0, MediaReason::Canceled});
    require(!peers.tx().next_chunk(1), "cancel forbids newly selected work");
    ok(peers.client.receive(frame.substr(split)), "discard late selected suffix");
    require(copied == 1, "late bytes reached the application after cancel");
    ok(peers.server.chunk_written(), "complete canceled frame");
    peers.from_server({Opcode::Abort, 1, 4, MediaReason::Canceled});
    ok(peers.tx().release_object(1), "sender release after abort");
    expect(peers.rx().release_object(1), WireError::TransferResource, "canceled worker still owns reservation");
    const MediaControl settled{Opcode::Settled, 1, 4, MediaReason::Canceled, MediaOutcome::Canceled};
    expect(peers.client.send_transfer(settled, control), WireError::TransferCredit, "settlement before credit");
    peers.from_client({Opcode::CreditReturn, 1, 4});
    expect(peers.client.send_transfer(settled, control), WireError::TransferResource, "settlement before owner release");
    expect(peers.tx().offer(full_offer(2, 2, 3, 1)), WireError::TransferState, "source still unsettled");
    worker = {};
    ok(peers.rx().release_object(1), "release canceled reservation after worker exit");
    peers.from_client(settled);
    peers.from_server({Opcode::Abort, 1, 4, MediaReason::Canceled});
    peers.from_client({Opcode::CreditReturn, 1, 4});
    expect(peers.tx().control({Opcode::Abort, 1, 3, MediaReason::Canceled}), WireError::TransferState,
           "conflicting duplicate abort");
    expect(peers.tx().control({Opcode::CreditReturn, 1, 5}), WireError::TransferState, "impossible late credit");
    require(peers.tx().available() == 4 && peers.rx().available() == 4, "late duplicates changed credit");
    transfer_full(peers, 2, 2, 3, 1, 4);
}

void races_and_resource_rejection() {
    Peers peers(small_profile());
    peers.offer(1, 1, 2, 1);
    expect(peers.rx().reserve_receive(1, 0, [](const MediaOffer&) { return false; }),
           WireError::TransferState, "stale offers cannot reserve");
    expect(peers.rx().reserve_receive(1, std::numeric_limits<std::uint64_t>::max(),
                                      [](const MediaOffer&) { return true; }),
           WireError::TransferResource, "reservation sum overflow");
    expect(peers.rx().reserve_receive(1, 1024, [](const MediaOffer&) { return true; }),
           WireError::TransferResource, "genuine pool exhaustion");
    const auto fixed = peers.receiver_pool.used();
    std::string frame;
    expect(peers.client.send_transfer({Opcode::Admit, 1}, frame), WireError::TransferState, "unreserved ADMIT");
    peers.from_client({Opcode::Reject, 1, 0, MediaReason::Resource});
    require(peers.receiver_pool.used() == fixed, "refusal leaked reservation");

    peers.offer(2, 2, 2, 1);
    ok(peers.tx().cancel_send(2), "sender cancel ahead of ADMIT");
    peers.admit(2, 2);
    require(!peers.tx().next_chunk(2), "ADMIT cannot revive pre-canceled offer");
    peers.from_server({Opcode::Abort, 2, 0, MediaReason::Canceled});
    ok(peers.tx().release_object(2), "zero-prefix sender cleanup");
    ok(peers.rx().release_object(2), "zero-prefix receiver cleanup");
    peers.from_client({Opcode::Settled, 2, 0, MediaReason::Canceled, MediaOutcome::Canceled});

    peers.offer(3, 3, 1, 1);
    peers.admit(3, 3);
    Assembly assembly(4);
    std::string_view selected;
    ok(peers.server.select_chunk(3, selected), "select final chunk");
    ok(peers.client.receive(selected, assembly.callbacks()), "receive final chunk");
    ok(peers.server.chunk_written(), "complete final chunk");
    peers.from_server({Opcode::End, 3, 4});
    peers.from_client({Opcode::Cancel, 3, 0, MediaReason::Stale});
    auto surface = peers.receiver_pool.reserve(4);
    expect(peers.rx().present(3, surface, [](const MediaOffer&) { return true; }),
           WireError::TransferState, "local cancel fences already-ended transfer");
    peers.from_server({Opcode::End, 3, 4});
    expect(peers.server.send_transfer({Opcode::Abort, 3, 4, MediaReason::Stale}, frame),
           WireError::TransferState, "late cancel cannot create another barrier");
    peers.from_client({Opcode::CreditReturn, 3, 4});
    ok(peers.tx().release_object(3), "end-race sender cleanup");
    ok(peers.rx().release_object(3), "end-race receiver cleanup");
    peers.from_client({Opcode::Settled, 3, 4, MediaReason::Stale, MediaOutcome::Canceled});
    expect(peers.tx().control({Opcode::Reject, 1, 0, MediaReason::Resource}), WireError::TransferState,
           "id older than bounded summary history");

    peers.offer(4, 4, 1, 1);
    peers.admit(4, 4);
    Assembly stale(4);
    ok(peers.server.select_chunk(4, selected), "select stale fixture chunk");
    ok(peers.client.receive(selected, stale.callbacks()), "receive stale fixture chunk");
    ok(peers.server.chunk_written(), "complete stale fixture chunk");
    peers.from_server({Opcode::End, 4, 4});
    expect(peers.rx().present(4, surface, [](const MediaOffer&) { return false; }),
           WireError::TransferState, "decline commit when source identity changed");
    expect(peers.rx().present(4, surface, [](const MediaOffer&) { return true; }),
           WireError::TransferState, "stale object may never retry presentation");
    peers.from_client({Opcode::CreditReturn, 4, 4});
    ok(peers.tx().release_object(4), "stale sender cleanup");
    ok(peers.rx().release_object(4), "stale receiver cleanup");
    peers.from_client({Opcode::Settled, 4, 4, MediaReason::Dependency, MediaOutcome::Rejected});
}

void fair_sender_rotation() {
    auto profile = small_profile();
    profile.slots = 2;
    ReservationPool pool(1024);
    TransferLedger sender(Role::Server, profile, core_capabilities, pool);
    for (std::uint64_t id : {10, 20}) {
        std::string image(16, 'q');
        auto charge = pool.reserve(image.capacity());
        ok(sender.offer(full_offer(id, 1, 4, 1, id), std::move(charge), std::move(image)),
           "publish independent source");
    }
    require(!sender.next_ready_chunk(0), "no selection before admission");
    ok(sender.control({Opcode::Admit, 10}), "admit first source");
    ok(sender.control({Opcode::Admit, 20}), "admit second source");
    std::uint64_t last = 0;
    for (const auto expected : {10U, 20U, 10U, 20U}) {
        const auto next = sender.next_ready_chunk(last);
        require(next && next->transfer == expected && next->bytes == 4, "fair transfer rotation");
        ok(sender.begin_chunk(*next), "commit one chunk");
        require(!sender.next_ready_chunk(last), "no second committed chunk");
        ok(sender.complete_chunk(), "write chunk");
        require(!sender.next_ready_chunk(last), "credit exhaustion stops media");
        ok(sender.control({Opcode::CreditReturn, next->transfer, next->offset + next->bytes}),
           "restore direction credit");
        last = next->transfer;
    }
    ok(sender.cancel_send(10), "cancel first source");
    const auto next = sender.next_ready_chunk(20);
    require(next && next->transfer == 20 && next->offset == 8, "skip canceled source");
}

void shared_credit_and_pool() {
    auto profile = small_profile();
    profile.slots = 2;
    TransferLedger receiver(Role::Client, profile, core_capabilities, ReservationPool(64));
    ok(receiver.offer(full_offer(1, 1, 2, 1, 11)), "first independent source");
    ok(receiver.offer(full_offer(2, 1, 2, 1, 12)), "second independent source");
    for (std::uint64_t id : {1, 2}) {
        ok(receiver.reserve_receive(id, 0, [](const MediaOffer&) { return true; }), "reserve source");
        ok(receiver.control({Opcode::Admit, id}), "admit source");
    }
    expect(receiver.begin_chunk({1, 1, 4}), WireError::TransferCredit, "noncontiguous offset");
    require(receiver.available() == 4, "bad offset cannot consume credit");
    ok(receiver.begin_chunk({1, 0, 4}), "reserve full direction credit for first source");
    ok(receiver.complete_chunk(), "complete first source chunk");
    expect(receiver.begin_chunk({2, 0, 4}), WireError::TransferCredit, "second source shares direction window");
    ok(receiver.free_staging(1, 4), "first source staging released");
    ok(receiver.control({Opcode::CreditReturn, 1, 4}), "first source credit returned");
    ok(receiver.begin_chunk({2, 0, 4}), "second source can use restored credit");
    ok(receiver.complete_chunk(), "complete second source chunk");
    ok(receiver.free_staging(2, 4), "second source staging released");
    ok(receiver.control({Opcode::CreditReturn, 2, 4}), "second source credit returned");
    require(receiver.available() == 4, "shared window balances exactly");

    ReservationPool shared(70);
    TransferLedger first(Role::Server, profile, core_capabilities, shared);
    TransferLedger second(Role::Server, profile, core_capabilities, shared);
    require(first.ready() && !second.ready(), "sibling sessions cannot exceed a shared budget");
}

void pipelined_same_source_regions() {
    auto profile = small_profile();
    profile.slots = 4;
    profile.offers = 4;
    profile.transfers = 4;
    profile.credit = 16;
    profile.chunk = 4;

    Peers peers(profile, 4096, core_capabilities | pipelined_regions_capability);
    // Reject pipelined regions while the initial Full is still unsettled.
    peers.offer(1, 1, 2, 1);
    {
        std::string r_bytes(8, '\x33');
        auto charge = peers.sender_pool.reserve(std::max<std::size_t>(8, std::string{}.capacity()));
        expect(peers.tx().offer(region_offer(2, 1, 1, 2, 1), std::move(charge), std::move(r_bytes)),
               WireError::TransferState, "cannot pipeline region before Full settles");
    }
    peers.admit(1, 1);
    {
        Assembly assembly(8);
        std::string_view selected;
        while (assembly.copied < 8) {
            ok(peers.server.select_chunk(1, selected), "select initial full chunk");
            ok(peers.client.receive(selected, assembly.callbacks()), "receive initial full chunk");
            ok(peers.server.chunk_written(), "complete initial full chunk");
        }
        peers.from_client({Opcode::CreditReturn, 1, 8});
        peers.from_server({Opcode::End, 1, 8});
        ok(peers.tx().release_object(1), "release initial full sender");
        auto backing = peers.receiver_pool.reserve(8);
        ok(peers.rx().present(1, backing, [](const MediaOffer&) { return true; }), "present initial full");
        ok(peers.rx().release_object(1), "release initial full receiver");
        peers.from_client({Opcode::Settled, 1, 8, MediaReason::None, MediaOutcome::Accepted});
    }

    // Pipeline two ordered same-source regions concurrently after Full acceptance.
    const auto offer_region = [&](std::uint64_t id, std::uint64_t seq) {
        auto desc = region_offer(id, 1, seq, 2, 1);
        auto charge = peers.sender_pool.reserve(std::max<std::size_t>(8, std::string{}.capacity()));
        require(static_cast<bool>(charge), "reserve pipelined region");
        std::string bytes(8, static_cast<char>(0x40 + seq));
        std::string frame;
        ok(peers.server.send_offer(desc, std::move(charge), std::move(bytes), frame), "send pipelined region offer");
        ok(peers.client.receive(frame), "receive pipelined region offer");
        peers.admit(id, 1);
    };
    offer_region(2, 1);
    offer_region(3, 2);
    require(peers.tx().progress(2)->admitted && peers.tx().progress(3)->admitted,
            "both pipelined same-source regions admitted concurrently");

    for (std::uint64_t id : {2U, 3U}) {
        Assembly assembly(8);
        std::string_view selected;
        while (assembly.copied < 8) {
            ok(peers.server.select_chunk(id, selected), "select pipelined region chunk");
            ok(peers.client.receive(selected, assembly.callbacks()), "receive pipelined region chunk");
            ok(peers.server.chunk_written(), "complete pipelined region chunk");
        }
        peers.from_client({Opcode::CreditReturn, id, 8});
        peers.from_server({Opcode::End, id, 8});
        ok(peers.tx().release_object(id), "release pipelined sender");
        auto backing = peers.receiver_pool.reserve(8);
        ok(peers.rx().present(id, backing, [](const MediaOffer&) { return true; }), "present pipelined region");
        ok(peers.rx().release_object(id), "release pipelined receiver");
        peers.from_client({Opcode::Settled, id, 8, MediaReason::None, MediaOutcome::Accepted});
    }
    require(peers.tx().available() == 16 && peers.rx().available() == 16, "pipelined credit balanced");

    // Canceling an active region blocks further pipelining until settled.
    offer_region(4, 3);
    ok(peers.tx().cancel_send(4), "cancel active region");
    {
        std::string r_bytes(8, '\x55');
        auto charge = peers.sender_pool.reserve(std::max<std::size_t>(8, std::string{}.capacity()));
        expect(peers.tx().offer(region_offer(5, 1, 4, 2, 1), std::move(charge), std::move(r_bytes)),
               WireError::TransferState, "canceled region blocks further pipelining");
    }

    // Legacy peer without pipelined_regions_capability rejects concurrent same-source regions.
    Peers legacy(profile, 4096, core_capabilities);
    legacy.offer(1, 1, 2, 1);
    legacy.admit(1, 1);
    {
        Assembly assembly(8);
        std::string_view selected;
        while (assembly.copied < 8) {
            ok(legacy.server.select_chunk(1, selected), "select legacy full chunk");
            ok(legacy.client.receive(selected, assembly.callbacks()), "receive legacy full chunk");
            ok(legacy.server.chunk_written(), "complete legacy full chunk");
        }
        legacy.from_client({Opcode::CreditReturn, 1, 8});
        legacy.from_server({Opcode::End, 1, 8});
        ok(legacy.tx().release_object(1), "release legacy full sender");
        auto backing = legacy.receiver_pool.reserve(8);
        ok(legacy.rx().present(1, backing, [](const MediaOffer&) { return true; }), "present legacy full");
        ok(legacy.rx().release_object(1), "release legacy full receiver");
        legacy.from_client({Opcode::Settled, 1, 8, MediaReason::None, MediaOutcome::Accepted});
    }
    {
        auto charge1 = legacy.sender_pool.reserve(std::max<std::size_t>(8, std::string{}.capacity()));
        ok(legacy.tx().offer(region_offer(2, 1, 1, 2, 1), std::move(charge1), std::string(8, '\x61')),
           "first legacy region accepted");
        auto charge2 = legacy.sender_pool.reserve(std::max<std::size_t>(8, std::string{}.capacity()));
        expect(legacy.tx().offer(region_offer(3, 1, 2, 2, 1), std::move(charge2), std::string(8, '\x62')),
               WireError::TransferState, "legacy peer forbids second concurrent same-source region");
    }
}

void fast_small_push_regions() {
    auto profile = small_profile();
    profile.slots = 4;
    profile.offers = 4;
    profile.transfers = 4;
    profile.credit = 32;
    profile.chunk = 16;

    const auto caps = core_capabilities | pipelined_regions_capability | fast_small_push_capability;
    Peers peers(profile, 4096, caps);
    // Initial full frames must never auto-admit and still require explicit Admit.
    peers.offer(1, 1, 2, 1);
    require(!peers.tx().progress(1)->admitted && !peers.rx().progress(1)->admitted,
            "full frame never auto-admits");
    peers.admit(1, 1);
    {
        Assembly assembly(8);
        std::string_view selected;
        while (assembly.copied < 8) {
            ok(peers.server.select_chunk(1, selected), "select full chunk");
            ok(peers.client.receive(selected, assembly.callbacks()), "receive full chunk");
            ok(peers.server.chunk_written(), "complete full chunk");
        }
        peers.from_client({Opcode::CreditReturn, 1, 8});
        peers.from_server({Opcode::End, 1, 8});
        ok(peers.tx().release_object(1), "release full sender");
        auto backing = peers.receiver_pool.reserve(8);
        ok(peers.rx().present(1, backing, [](const MediaOffer&) { return true; }), "present full");
        ok(peers.rx().release_object(1), "release full receiver");
        peers.from_client({Opcode::Settled, 1, 8, MediaReason::None, MediaOutcome::Accepted});
    }

    // Small Region after settled Full auto-admits on both peers and streams in 1 flight.
    std::string offer_frame;
    auto charge = peers.sender_pool.reserve(std::max<std::size_t>(8, std::string{}.capacity()));
    ok(peers.server.send_offer(region_offer(2, 1, 1, 2, 1), std::move(charge), std::string(8, '\x77'), offer_frame),
       "send fast-push region offer");
    require(peers.tx().progress(2)->admitted, "server auto-admits small region");
    std::string_view chunk_frame;
    ok(peers.server.select_chunk(2, chunk_frame), "server selects chunk without waiting for Admit");
    std::string bundle = offer_frame;
    bundle.append(chunk_frame);
    ok(peers.server.chunk_written(), "complete fast-push chunk");
    std::string end_frame;
    ok(peers.server.send_transfer({Opcode::End, 2, 8}, end_frame), "send fast-push End");
    bundle.append(end_frame);

    Assembly assembly(8);
    ok(peers.client.receive(bundle, assembly.callbacks()), "client receives Offer+Chunk+End in one flight");
    require(assembly.copied == 8 && peers.rx().progress(2)->admitted && peers.rx().progress(2)->barrier,
            "client auto-admitted and assembled fast-push in one flight");
    ok(peers.tx().release_object(2), "release fast-push sender");
    auto backing = peers.receiver_pool.reserve(8);
    ok(peers.rx().present(2, backing, [](const MediaOffer&) { return true; }), "present fast-push");
    ok(peers.rx().release_object(2), "release fast-push receiver");
    peers.from_client({Opcode::CreditReturn, 2, 8});
    peers.from_client({Opcode::Settled, 2, 8, MediaReason::None, MediaOutcome::Accepted});
    require(peers.tx().available() == 32 && peers.rx().available() == 32, "fast-push credit balanced");

    // Oversized region above profile.chunk must not auto-admit.
    std::string big_offer;
    auto big_charge = peers.sender_pool.reserve(std::max<std::size_t>(24, std::string{}.capacity()));
    ok(peers.server.send_offer(region_offer(3, 1, 2, 6, 1), std::move(big_charge), std::string(24, '\x55'), big_offer),
       "send oversized region offer");
    ok(peers.client.receive(big_offer), "receive oversized region offer");
    require(!peers.tx().progress(3)->admitted && !peers.rx().progress(3)->admitted,
            "oversized region requires explicit Admit");

    // Forgetting a destroyed source revokes fast-push eligibility so stale IDs cannot accumulate.
    peers.tx().forget_source(1);
    peers.rx().forget_source(1);
    peers.from_client({Opcode::Reject, 3, 0, MediaReason::Canceled});
    std::string post_destroy;
    auto post_charge = peers.sender_pool.reserve(std::max<std::size_t>(8, std::string{}.capacity()));
    ok(peers.server.send_offer(region_offer(4, 1, 3, 2, 1), std::move(post_charge), std::string(8, '\x33'), post_destroy),
       "send post-forget region offer");
    ok(peers.client.receive(post_destroy), "receive post-forget region offer");
    require(!peers.tx().progress(4)->admitted && !peers.rx().progress(4)->admitted,
            "forgotten source does not auto-admit");
}

}  // namespace

int main() {
    try {
        cancellation_and_recovery();
        races_and_resource_rejection();
        shared_credit_and_pool();
        fair_sender_rotation();
        pipelined_same_source_regions();
        fast_small_push_regions();
        require(valid_profile(goyshell_profile()) && goyshell_profile().slots == 24 &&
                goyshell_profile().chunk == 65536 &&
                goyshell_profile().credit == 4U * 1024U * 1024U, "goyshell high-BDP profile bounds");
        Peers largest(reference_profile, 128ULL * 1024 * 1024);
        transfer_full(largest, 1, 1, 3840, 2160, reference_profile.credit);
        std::cout << "Transferred exact 3840x2160 RGBA fixture through the 2 MiB credit window\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
