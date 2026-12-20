#include "xgshell/protocol/session_codec.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <utility>

namespace {

using namespace xgshell::protocol;

void require(bool ok, const std::string& context) {
    if (!ok) throw std::runtime_error(context);
}

void expect(WireError actual, WireError expected, const std::string& context) {
    if (actual != expected) {
        throw std::runtime_error(context + ": expected " + describe(expected) +
                                 ", got " + describe(actual));
    }
}

std::string hex_bytes(std::string_view hex) {
    require(hex.size() % 2 == 0, "odd fixture hex length");
    std::string bytes;
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const auto value = std::stoul(std::string(hex.substr(i, 2)), nullptr, 16);
        bytes.push_back(static_cast<char>(value));
    }
    return bytes;
}

struct Vector {
    Role sender;
    std::string bytes;

    Opcode opcode() const {
        return static_cast<Opcode>((static_cast<unsigned char>(bytes[6]) << 8) |
                                   static_cast<unsigned char>(bytes[7]));
    }
    std::string_view payload() const { return std::string_view(bytes).substr(header_size); }
};

using Vectors = std::map<std::string, Vector>;

Vectors load_vectors(const char* file) {
    std::ifstream input(file);
    require(static_cast<bool>(input), "open reviewed vectors");
    Vectors result;
    std::string name, hex;
    char sender = 0;
    while (input >> name >> sender >> hex) {
        const auto added = result.emplace(name, Vector{sender == 'S' ? Role::Server : Role::Client,
                                                       hex_bytes(hex)});
        require(added.second, "duplicate vector " + name);
    }
    require(input.eof() && result.size() == 40, "fixture inventory changed");
    return result;
}

WireError expected_error(const std::string& name) {
    const std::map<std::string, WireError> invalid{
        {"ipc_attach", WireError::BadMagic}, {"unknown_opcode", WireError::UnknownOpcode},
        {"bad_version", WireError::VersionMismatch}, {"bad_flags", WireError::UnsupportedFlags},
        {"oversized_length", WireError::InvalidLength}, {"short_fixed_body", WireError::InvalidLength},
        {"bad_launch_nul", WireError::InvalidPayload}, {"truncated_at_eof", WireError::Truncated},
    };
    const auto it = invalid.find(name);
    return it == invalid.end() ? WireError::None : it->second;
}

void verify_vectors(const Vectors& vectors) {
    for (const auto& [name, fixture] : vectors) {
        const auto expected = expected_error(name);
        const bool is_chunk = fixture.opcode() == Opcode::Chunk;
        if (expected == WireError::None) {
            std::string encoded;
            expect(encode_frame(fixture.opcode(), fixture.payload(), fixture.sender, reference_profile,
                                core_capabilities, encoded), WireError::None, name);
            require(encoded == fixture.bytes, "byte-exact encoding " + name);
        }
        for (std::size_t split = 0; split <= fixture.bytes.size(); ++split) {
            FrameReader reader(fixture.sender, reference_profile);
            unsigned completed = 0;
            bool reserved = false;
            std::string chunk;
            FrameSink sink;
            sink.frame = [&](const Header& header, std::string_view payload) {
                require(header.opcode == fixture.opcode() && payload == fixture.payload(), name);
                ++completed;
                return WireError::None;
            };
            sink.begin_chunk = [&](const ChunkPrefix& prefix) {
                require(prefix.bytes == fixture.payload().size() - chunk_prefix_size, name);
                reserved = true;
                return WireError::None;
            };
            sink.chunk_data = [&](std::string_view data, bool last) {
                require(reserved, "data before chunk admission");
                chunk.append(data);
                if (last) ++completed;
                return WireError::None;
            };
            const std::string_view bytes(fixture.bytes);
            reader.feed(bytes.substr(0, split), sink);
            if (split < bytes.size()) require(completed == 0, name + " completed mid-frame");
            reader.feed(bytes.substr(split), sink);
            expect(reader.finish(), expected, name);
            require(completed == (expected == WireError::None ? 1U : 0U), name + " completion count");
            if (is_chunk) require(chunk == fixture.payload().substr(chunk_prefix_size), name + " chunk");
        }
    }
}

void verify_framing_faults(const Vectors& fixtures) {
    const auto& hello = fixtures.at("hello").bytes;
    for (std::size_t count = 1; count < hello.size(); ++count) {
        FrameReader reader(Role::Server, reference_profile);
        expect(reader.feed(std::string_view(hello).substr(0, count), {}), WireError::None, "partial frame");
        expect(reader.finish(), WireError::Truncated, "EOF at every partial position");
        expect(reader.feed(hello, {}), WireError::Truncated, "truncation must be sticky");
    }
    FrameReader incoming_client(Role::Client, reference_profile);
    expect(incoming_client.feed(std::string_view(hello).substr(0, header_size), {}),
           WireError::WrongDirection, "wrong direction at header");
    FrameReader chunk_reader(Role::Server, reference_profile);
    FrameSink sink;
    unsigned media_callbacks = 0;
    sink.chunk_data = [&](std::string_view, bool) {
        ++media_callbacks;
        return WireError::None;
    };
    const auto& chunk = fixtures.at("chunk0").bytes;
    expect(chunk_reader.feed(std::string_view(chunk).substr(0, header_size + chunk_prefix_size - 1), sink),
           WireError::None, "wait for complete media prefix");
    expect(chunk_reader.feed(std::string_view(chunk).substr(header_size + chunk_prefix_size - 1), sink),
           WireError::MediaNotAdmitted, "default reject without reservation");
    require(media_callbacks == 0, "unadmitted media reached sink");

    unsigned count = 0;
    sink.frame = [&](const Header&, std::string_view) { ++count; return WireError::None; };
    FrameReader concatenated(Role::Server, reference_profile);
    expect(concatenated.feed(fixtures.at("ping").bytes + fixtures.at("pong").bytes, sink),
           WireError::None, "process concatenated frames");
    require(count == 2, "incorrect concatenated frame count");

    auto invalid_utf8 = fixtures.at("typed_bootstrap_failure").bytes;
    invalid_utf8[header_size + 14] = static_cast<char>(0xc0);
    FrameReader utf8(Role::Server, reference_profile);
    expect(utf8.feed(invalid_utf8, {}), WireError::InvalidPayload, "overlong UTF-8");

    auto bad_region = fixtures.at("region_offer").bytes;
    bad_region[header_size + 71] = static_cast<char>(0xff);
    FrameReader rect(Role::Server, reference_profile);
    expect(rect.feed(bad_region, {}), WireError::InvalidPayload, "negative source rectangle");
}

void handshake(SessionCodec& server, SessionCodec& client, const Vectors& fixtures) {
    std::string frame;
    expect(server.send_hello(frame), WireError::None, "send hello");
    require(frame == fixtures.at("hello").bytes, "hello bytes");
    for (const char octet : frame) {
        expect(client.receive({&octet, 1}), WireError::None, "receive hello a byte at a time");
    }
    expect(client.send_selection(frame), WireError::None, "send profile selection");
    require(frame == fixtures.at("select").bytes, "selection bytes");
    expect(server.receive(frame), WireError::None, "receive selection");
    expect(server.send_ack(frame), WireError::None, "send profile acknowledgment");
    require(frame == fixtures.at("hello_ack").bytes, "ACK bytes");
    expect(client.receive(frame), WireError::None, "receive acknowledgment");
    require(client.phase() == SessionPhase::Negotiated && server.phase() == SessionPhase::Negotiated,
            "bidirectional endpoints failed to negotiate");
}

void verify_session(const Vectors& fixtures) {
    SessionCodec server(Role::Server, {}), client(Role::Client, {});
    std::string frame;
    expect(client.send(Opcode::Launch, fixtures.at("launch_literal_argv").payload(), frame),
           WireError::InvalidState, "launch before ACK");
    handshake(server, client, fixtures);
    const auto& launch_wire = fixtures.at("launch_literal_argv");
    LaunchRequest request;
    expect(parse_launch(launch_wire.payload(), reference_profile, request), WireError::None, "parse literal launch");
    require(request.executable == "xterm" && request.arguments == std::vector<std::string>{"", "a b", "$(id)"},
            "argv did not survive round trip");
    expect(client.send(Opcode::Launch, payload_for(request), frame), WireError::None, "send validated launch");
    require(frame == launch_wire.bytes, "launch bytes");
    expect(server.receive(frame), WireError::None, "receive launch");
    expect(client.send(Opcode::Launch, payload_for(request), frame),
           WireError::InvalidState, "duplicate launch");
    expect(server.send(Opcode::Stage, fixtures.at("stage_4").payload(), frame),
           WireError::InvalidState, "stage skipped");
    for (const auto* name : {"stage_3", "stage_4", "stage_5"}) {
        expect(server.send(Opcode::Stage, fixtures.at(name).payload(), frame), WireError::None, name);
        expect(client.receive(frame), WireError::None, name);
    }
    expect(server.send(Opcode::Chunk, fixtures.at("chunk0").payload(), frame),
           WireError::MediaNotAdmitted, "sender has no authorized credit ledger yet");

    const auto refresh = hex_bytes("000000000000000200000000000000010000000000000001");
    expect(client.send(Opcode::RefreshRequest, refresh, frame), WireError::InvalidState, "media wait state");
    require(client.first_content_accepted(), "mark local presentation accepted");
    expect(client.send(Opcode::RefreshRequest, refresh, frame), WireError::None, "post-presentation refresh");
    expect(server.receive(frame), WireError::None, "receive refresh request");

    const auto stop = hex_bytes("000000000000000300010000");
    expect(client.send(Opcode::Stop, stop, frame), WireError::None, "request stop");
    expect(server.receive(frame), WireError::None, "receive stop");
    const auto exit_payload = hex_bytes("00000000000000030002000000000000");
    expect(server.send(Opcode::Exit, exit_payload, frame), WireError::None, "send terminal cleanup outcome");
    expect(client.receive(frame), WireError::None, "receive terminal cleanup outcome");
    expect(client.finish(), WireError::None, "normal EOF after EXIT");
    expect(client.receive(fixtures.at("ping").bytes), WireError::InvalidState, "traffic after EOF");

    SessionCodec unnegotiated(Role::Server, {});
    expect(unnegotiated.receive(launch_wire.bytes.substr(0, header_size)),
           WireError::InvalidState, "incoming early launch rejected at header");
    SessionCodec eof(Role::Client, {});
    expect(eof.finish(), WireError::UnexpectedEof, "EOF without negotiation");
    SessionCodec initial_failure(Role::Client, {});
    expect(initial_failure.receive(fixtures.at("typed_bootstrap_failure").bytes),
           WireError::None, "typed bootstrap error");
    expect(initial_failure.finish(), WireError::None, "EOF after the typed early error");
}

void verify_negotiation_limits(const Vectors& fixtures) {
    std::string frame;
    SessionCodec unknown_bit(Role::Client, {});
    auto bad_hello = fixtures.at("hello").bytes;
    bad_hello[header_size + 4] = static_cast<char>(0x80);
    bad_hello[header_size + 12] = static_cast<char>(0x80);
    expect(unknown_bit.receive(bad_hello), WireError::IncompatibleCapabilities, "unknown mandatory bit");
    auto requires_lz4 = fixtures.at("hello").bytes;
    requires_lz4[header_size + 11] = 0x7f;
    requires_lz4[header_size + 19] = 0x7f;
    SessionCodec raw_only(Role::Client, {});
    expect(raw_only.receive(requires_lz4), WireError::IncompatibleCapabilities,
           "recognized feature required but unavailable locally");

    SessionCodec mismatched(Role::Client, {});
    expect(mismatched.receive(fixtures.at("hello").bytes), WireError::None, "read known caps");
    expect(mismatched.send_selection(frame), WireError::None, "publish selection");
    auto other_ack = fixtures.at("hello_ack").bytes;
    other_ack.back() = 2;
    expect(mismatched.receive(other_ack), WireError::InvalidProfile, "ACK changed negotiated limits");

    Hello with_lz4;
    with_lz4.supported |= lz4_capability;
    with_lz4.ceiling.chunk = 32768;
    auto preferred = reference_profile;
    preferred.credit = 131072;
    preferred.chunk = 8192;
    SessionCodec server(Role::Server, with_lz4), client(Role::Client, with_lz4, preferred);
    expect(server.send_hello(frame), WireError::None, "optional negotiated codec");
    expect(client.receive(frame), WireError::None, "receive codec advertisement");
    expect(client.send_selection(frame), WireError::None, "reduce profile");
    expect(server.receive(frame), WireError::None, "server accepts supported reduction");
    expect(server.send_ack(frame), WireError::None, "echo reduced profile");
    expect(client.receive(frame), WireError::None, "confirm reduced profile");
    require(client.selection()->enabled == (core_capabilities | lz4_capability) &&
            same_profile(client.selection()->effective, preferred), "optional codec or profile mismatch");

    Hello with_goyshell;
    with_goyshell.supported |= optional_capabilities;
    SessionCodec g_srv(Role::Server, with_goyshell), g_cli(Role::Client, with_goyshell);
    expect(g_srv.send_hello(frame), WireError::None, "goyshell hello");
    expect(g_cli.receive(frame), WireError::None, "receive goyshell hello");
    expect(g_cli.send_selection(frame), WireError::None, "goyshell selection");
    expect(g_srv.receive(frame), WireError::None, "receive goyshell selection");
    expect(g_srv.send_ack(frame), WireError::None, "goyshell ack");
    expect(g_cli.receive(frame), WireError::None, "receive goyshell ack");
    require(g_cli.selection()->enabled == (core_capabilities | optional_capabilities),
            "negotiated zstd and pipelined regions capabilities");

    const auto parsed_offer = parse_offer(fixtures.at("region_offer").payload(), reference_profile, core_capabilities);
    require(parsed_offer && parsed_offer->kind == 2 && !parsed_offer->regions.empty(), "typed parse_offer");
    const auto parsed_meta = parse_window_meta(fixtures.at("window_create").payload(), reference_profile);
    require(parsed_meta && parsed_meta->id == 1, "typed parse_window_meta");

    LaunchRequest max{1, false, false, false, 1920, 1080, "xterm", {}};
    max.arguments.resize(256);
    for (unsigned i = 0; i < 8; ++i) max.arguments[i].assign(16384, 'a');
    max.arguments[0].resize(16379);
    const auto body = payload_for(max);
    require(body.size() == 131606, "largest launch size");
    expect(encode_frame(Opcode::Launch, body, Role::Client, reference_profile, core_capabilities, frame),
           WireError::None, "largest legal launch");
    expect(parse_launch(body, reference_profile, max), WireError::None, "read largest legal launch");
    max.arguments.back() = "extra";
    require(payload_for(max).empty(), "encoder accepted oversized argument sum");

    for (const auto& bad : std::vector<std::pair<bool, std::string>>{
             {true, "/usr/bin/../sh"}, {true, "/usr/./bin/sh"}, {true, "/usr/bin//sh"},
             {true, "/usr/bin/"}, {true, "/"}, {false, "."}, {false, ".."}, {false, "xterm\nid"}}) {
        LaunchRequest probe{1, bad.first, false, false, 800, 600, bad.second, {}};
        LaunchRequest decoded;
        expect(parse_launch(payload_for(probe), reference_profile, decoded),
               WireError::InvalidPayload, "reject unnormalized or control-char executable");
    }
}

}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "pass reviewed vector file path");
        const auto fixtures = load_vectors(argv[1]);
        verify_vectors(fixtures);
        verify_framing_faults(fixtures);
        verify_session(fixtures);
        verify_negotiation_limits(fixtures);
        std::cout << "40 reviewed vectors, fragmentation, parser faults and bidirectional negotiation passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
