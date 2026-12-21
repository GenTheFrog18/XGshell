#include "transport/recovery_episode.hpp"
#include "transport/transfer_deadline.hpp"

#include "protocol/bytes.hpp"

#include <cstdlib>
#include <iostream>
#include <stdexcept>

namespace {

using namespace std::chrono_literals;
using namespace xgshell::transport;
using namespace xgshell::protocol;

void check(bool result, const char* message) {
    if (!result) throw std::runtime_error(message);
}

void watchdog() {
    Deadline zero{};
    TransferDeadline absent(zero);
    TransferProgress state{};
    check(absent.observe(state, zero + 9s) == MediaDeadline::Live, "admission before deadline");
    check(absent.observe(state, zero + 10s) == MediaDeadline::Timeout, "admission timeout");
    TransferDeadline blocked(zero);
    state.admitted = true;
    check(blocked.observe(state, zero) == MediaDeadline::Live, "admitted transfer");
    check(blocked.observe(state, zero + 29s) == MediaDeadline::Live, "stall within the limit");
    check(blocked.observe(state, zero + 30s) == MediaDeadline::Cancel, "no-progress must cancel");
    state.canceled = true;
    check(blocked.observe(state, zero + 30s) == MediaDeadline::Live, "release deadline starts on cancellation");
    check(blocked.observe(state, zero + 60s) == MediaDeadline::Settlement, "missing settlement becomes fatal");
    TransferDeadline trickle(zero);
    state = {0, 0, true, false, false};
    for (int i = 0; i < 9; ++i) {
        state.complete++;
        check(trickle.observe(state, zero + i * 20s) == MediaDeadline::Live, "small meaningful progress");
    }
    check(trickle.observe(state, zero + 180s) == MediaDeadline::Cancel, "trickle never extends absolute deadline");
}

void writer() {
    Deadline now{};
    LaunchRequest launch;
    launch.request = 1;
    launch.executable = "fixture";
    launch.width = launch.height = 32;
    ReservationPool sender(16U * 1024U * 1024U), receiver(16U * 1024U * 1024U);
    SessionController server(Role::Server, now), client(Role::Client, now, {}, launch);
    const auto relay = [&](SessionController& from, SessionController& to) {
        const std::string bytes(from.outgoing());
        check(!bytes.empty(), "expected a serialized frame");
        from.written(bytes.size(), now);
        to.receive(bytes, now);
    };
    server.enable_media(sender);
    FrameSink sink;
    sink.begin_chunk = [](const ChunkPrefix&) { return WireError::None; };
    sink.chunk_data = [](std::string_view, bool) { return WireError::None; };
    client.enable_media(receiver, sink);
    relay(server, client);
    relay(client, server);
    relay(server, client);
    relay(client, server);
    for (auto stage : {3, 4, 5}) {
        check(server.report_stage(stage, now), "stage publication");
        relay(server, client);
    }
    std::string descriptor;
    append(descriptor, std::uint64_t{1});
    append(descriptor, std::uint8_t{1});
    append(descriptor, std::uint8_t{0});
    append(descriptor, std::uint16_t{0});
    append(descriptor, std::uint32_t{3072});
    append(descriptor, std::uint32_t{3072});
    for (std::uint64_t value : {1, 1, 1, 0, 1, 0}) append(descriptor, value);
    for (std::uint32_t value : {32, 32, 96}) append(descriptor, value);
    append(descriptor, std::uint8_t{1});
    std::string pixels(3072, 'p');
    auto charge = sender.reserve(pixels.capacity());
    check(server.offer(descriptor, charge, std::move(pixels), now), "offer raw bytes");
    charge = {};
    relay(server, client);
    check(client.transfers()->reserve_receive(1, 0, [](const MediaOffer&) { return true; }) == WireError::None &&
          client.media_control({Opcode::Admit, 1}, now), "reserve and admit before data");
    relay(client, server);
    check(server.schedule_media(now), "schedule first chunk");
    check(!server.schedule_media(now), "cannot commit a second buffered chunk");
    const auto chunk_size = server.outgoing().size();
    const std::string prefix(server.outgoing().substr(0, 17));
    server.written(prefix.size(), now);
    client.receive(prefix, now);
    now += 15s;
    server.tick(now);
    check(server.outgoing().size() == chunk_size - prefix.size(), "heartbeat did not splice selected chunk");
    relay(server, client);
    check(server.outgoing().size() == header_size + 16, "heartbeat is next after selected chunk");
    check(!server.schedule_media(now), "queued heartbeat has priority at a chunk boundary");
    relay(server, client);
    while (!client.outgoing().empty()) relay(client, server);
    check(server.failure() == SessionFailure::None && client.failure() == SessionFailure::None,
          "heartbeat survives media backpressure");
}

void recovery_episode() {
    Deadline t0{};
    RecoveryEpisode ep({10s, 200ms, 1000ms, 3});
    check(!ep.active() && ep.ready(t0) && !ep.exhausted(t0), "fresh recovery episode");
    ep.trigger(t0);
    check(ep.active() && ep.ready(t0) && !ep.exhausted(t0), "triggered episode ready immediately");
    check(ep.record_failure(t0 + 100ms), "first failure allows retry");
    check(!ep.ready(t0 + 250ms) && ep.ready(t0 + 300ms), "200ms exponential backoff");
    check(ep.record_failure(t0 + 300ms), "second failure allows retry");
    check(!ep.ready(t0 + 650ms) && ep.ready(t0 + 700ms), "400ms exponential backoff");
    check(ep.record_failure(t0 + 700ms), "third failure allows final retry");
    check(!ep.ready(t0 + 1400ms) && ep.ready(t0 + 1500ms), "800ms exponential backoff");
    check(!ep.record_failure(t0 + 1500ms) && ep.exhausted(t0 + 1500ms), "fourth failure exhausts episode");
    ep.reset();
    check(!ep.active() && ep.failures() == 0 && ep.ready(t0 + 20s), "reset clears episode state");
    ep.trigger(t0);
    check(ep.exhausted(t0 + 10s), "overall episode deadline bounds recovery");
}

}  // namespace

int main() {
    try {
        watchdog();
        recovery_episode();
        writer();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
