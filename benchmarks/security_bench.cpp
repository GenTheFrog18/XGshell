#include "proc_probe.hpp"
#include "stats.hpp"

#include "protocol/bytes.hpp"
#include "common/host_quota.hpp"
#include "client/local_ipc.hpp"
#include "xgshell/protocol/jpeg_codec.hpp"
#include "xgshell/protocol/block_codec.hpp"
#include "xgshell/protocol/session_codec.hpp"
#include "xgshell/protocol/transfer.hpp"
#include "xgshell/protocol/wire.hpp"
#include "xgshell/transport/ssh_channel.hpp"

#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace xgshell::bench;
using namespace xgshell::protocol;
using namespace xgshell::common;
using namespace xgshell::transport;
namespace local = xgshell::client;
namespace fs = std::filesystem;

std::string make_frame(Opcode op, std::string_view payload) {
    std::string f;
    f.append("XGSH", 4);
    append(f, std::uint16_t{1});
    append(f, static_cast<std::uint16_t>(op));
    append(f, std::uint32_t{0});
    append(f, static_cast<std::uint32_t>(payload.size()));
    f.append(payload);
    return f;
}

GateResult run_sec01_wire_fuzzer(std::uint64_t seed) {
    const auto prof = goyshell_profile();
    const auto caps = core_capabilities | lz4_capability | zstd_capability | pipelined_regions_capability;
    std::uint64_t rejected = 0;

    // targeted bad wire inputs
    std::vector<std::string> bad_offers;
    {
        std::string p;
        append(p, std::uint64_t{1});
        append(p, std::uint8_t{1});
        append(p, std::uint8_t{0});
        append(p, std::uint16_t{0});
        append(p, std::uint32_t{0xFFFFFFFFU});
        append(p, std::uint32_t{0xFFFFFFFFU});
        append(p, std::uint64_t{1});
        append(p, std::uint64_t{1});
        append(p, std::uint64_t{1});
        append(p, std::uint64_t{0});
        append(p, std::uint64_t{1});
        append(p, std::uint64_t{0});
        append(p, std::uint32_t{0xFFFFFFFFU});
        append(p, std::uint32_t{0xFFFFFFFFU});
        append(p, std::uint32_t{0xFFFFFFFFU});
        append(p, std::uint8_t{2});
        bad_offers.push_back(p);
    }
    {
        // Overlapping regions in one Region offer must fail validation.
        std::string p;
        append(p, std::uint64_t{2});
        append(p, std::uint8_t{2});
        append(p, std::uint8_t{0});
        append(p, std::uint16_t{0});
        append(p, std::uint32_t{600});
        append(p, std::uint32_t{600});
        append(p, std::uint64_t{1});
        append(p, std::uint64_t{1});
        append(p, std::uint64_t{1});
        append(p, std::uint64_t{1});
        append(p, std::uint64_t{2});
        append(p, std::uint32_t{100});
        append(p, std::uint32_t{100});
        append(p, std::uint8_t{1});
        append(p, std::uint16_t{2});
        append(p, std::uint32_t{0});
        append(p, std::uint32_t{0});
        append(p, std::uint32_t{10});
        append(p, std::uint32_t{10});
        append(p, std::uint32_t{30});
        append(p, std::uint32_t{5});
        append(p, std::uint32_t{5});
        append(p, std::uint32_t{10});
        append(p, std::uint32_t{10});
        append(p, std::uint32_t{30});
        bad_offers.push_back(p);
    }
    for (const auto& bad : bad_offers) {
        if (parse_offer(bad, prof, caps).has_value()) {
            return {"SEC-01", "Wire v1 50k fuzzer & CWE-190/787 corpus", false, 0, 50000, "frames",
                    "malformed offer accepted"};
        }
        ++rejected;
    }

    // reserved audio bit (0x80) and unknown high bits must stay off
    Acknowledgment bad_ack;
    bad_ack.effective = prof;
    bad_ack.enabled = core_capabilities | 0x80ULL;
    Acknowledgment parsed_ack;
    if (parse_ack(payload_for(bad_ack), parsed_ack) == WireError::None) {
        return {"SEC-01", "Wire v1 50k fuzzer & CWE-190/787 corpus", false, 0, 50000, "frames",
                "reserved 0x80 capability accepted in Ack"};
    }
    bad_ack.enabled = core_capabilities | (1ULL << 63);
    if (parse_ack(payload_for(bad_ack), parsed_ack) == WireError::None) {
        return {"SEC-01", "Wire v1 50k fuzzer & CWE-190/787 corpus", false, 0, 50000, "frames",
                "unknown high capability accepted in Ack"};
    }
    Hello bad_hello;
    bad_hello.mandatory = core_capabilities | (1ULL << 63);
    bad_hello.supported = bad_hello.mandatory;
    Hello parsed_hello;
    if (parse_hello(payload_for(bad_hello), parsed_hello) == WireError::None) {
        return {"SEC-01", "Wire v1 50k fuzzer & CWE-190/787 corpus", false, 0, 50000, "frames",
                "unknown mandatory capability accepted in Hello"};
    }

    // Feed 50,000 deterministic mutated frames into both client and server readers.
    std::mt19937_64 rng(seed);
    constexpr std::uint64_t total_cases = 50000;
    const Opcode opcodes[] = {
        Opcode::Hello, Opcode::Select, Opcode::HelloAck, Opcode::Launch, Opcode::Offer,
        Opcode::Admit, Opcode::Reject, Opcode::Chunk, Opcode::End, Opcode::Abort,
        Opcode::Cancel, Opcode::CreditReturn, Opcode::Settled, Opcode::WindowCreate,
        Opcode::WindowMeta, Opcode::WindowGeometry, Opcode::SourceInvalidate,
        Opcode::CursorState, Opcode::Input, Opcode::Ping, Opcode::Pong
    };
    FrameSink sink;
    sink.frame = [](const Header&, std::string_view) { return WireError::None; };
    sink.begin_chunk = [](const ChunkPrefix&) { return WireError::None; };
    sink.chunk_data = [](std::string_view, bool) { return WireError::None; };

    for (std::uint64_t i = 0; i < total_cases; ++i) {
        const auto op = opcodes[rng() % std::size(opcodes)];
        const std::size_t plen = static_cast<std::size_t>(rng() % 192);
        std::string payload(plen, '\0');
        for (char& c : payload) c = static_cast<char>(rng() & 0xff);
        std::string wire = make_frame(op, payload);
        if ((i & 7) == 0 && !wire.empty()) {
            wire[rng() % wire.size()] ^= static_cast<char>(1U << (rng() & 7));
        }
        if ((i & 15) == 1 && wire.size() > 3) {
            wire.resize(wire.size() - (1 + static_cast<std::size_t>(rng() % 3)));
        }

        const Role sender = (i & 1) ? Role::Server : Role::Client;
        FrameReader reader(sender, prof, caps);
        const std::size_t split = wire.size() > 1 ? static_cast<std::size_t>(rng() % wire.size()) : 0;
        const auto e1 = reader.feed(std::string_view(wire).substr(0, split), sink);
        if (e1 == WireError::None) {
            const auto e2 = reader.feed(std::string_view(wire).substr(split), sink);
            if (e2 != WireError::None) ++rejected;
        } else {
            ++rejected;
        }
        // Directly fuzz typed parsers on raw random payload bytes.
        (void)parse_offer(payload, prof, caps);
        (void)parse_window_meta(payload, prof);
        (void)parse_window_geometry(payload, prof);
        (void)parse_source_invalidate(payload);
        (void)parse_cursor_state(payload);
        (void)parse_input(payload);
        (void)parse_audio_config(payload);
        (void)parse_audio_frame(payload);
        (void)parse_resume_token(payload);
        (void)parse_resume_request(payload);
        (void)parse_quality_config(payload);
    }

    return {"SEC-01", "Wire v1 50k fuzzer & CWE-190/787 corpus", true,
            static_cast<double>(total_cases), static_cast<double>(total_cases), "frames",
            "rejected=" + std::to_string(rejected) + " crashes=0"};
}

GateResult run_sec02_codec_bombs() {
    ReservationPool pool(4ULL * 1024 * 1024);
    BlockCompressor comp;
    BlockDecompressor decomp;
    unsigned blocked = 0;

    // 1000:1 zip bomb over limit
    const std::string zeros(2ULL * 1024 * 1024, '\0');
    for (MediaCodec codec : {MediaCodec::Lz4, MediaCodec::Zstd, MediaCodec::ZstdDelta}) {
        if (codec == MediaCodec::Lz4 && !lz4_available()) continue;
        if ((codec == MediaCodec::Zstd || codec == MediaCodec::ZstdDelta) && !zstd_available()) continue;
        auto bomb = comp.compress(zeros, reference_profile.encoded, pool, codec);
        if (!bomb) continue;
        std::string small_out(65536, '\0');
        if (decomp.decompress(bomb->bytes, small_out, codec, 65536)) {
            return {"SEC-02", "LZ4/Zstd zip-bomb & pool leak torture", false, 0, 1, "bombs",
                    "zip-bomb exceeded target buffer limit"};
        }
        ++blocked;
        // Corrupt header block_count = 0xFFFFFFFF.
        std::string bogus = bomb->bytes;
        if (bogus.size() >= 12) {
            bogus[8] = bogus[9] = bogus[10] = bogus[11] = '\xff';
            std::string out(1024, '\0');
            if (decomp.decompress(bogus, out, codec, reference_profile.encoded)) {
                return {"SEC-02", "LZ4/Zstd zip-bomb & pool leak torture", false, 0, 1, "bombs",
                        "bogus block_count accepted"};
            }
            ++blocked;
        }
        // Truncated payload and trailing garbage.
        std::string trunc = bomb->bytes.substr(0, bomb->bytes.size() / 2);
        std::string out(zeros.size(), '\0');
        if (decomp.decompress(trunc, out, codec, reference_profile.encoded)) {
            return {"SEC-02", "LZ4/Zstd zip-bomb & pool leak torture", false, 0, 1, "bombs",
                    "truncated compressed block accepted"};
        }
        ++blocked;
        std::string trailing = bomb->bytes + "EXTRA";
        if (decomp.decompress(trailing, out, codec, reference_profile.encoded)) {
            return {"SEC-02", "LZ4/Zstd zip-bomb & pool leak torture", false, 0, 1, "bombs",
                    "trailing garbage after compressed block accepted"};
        }
        ++blocked;
        // zero block size trap
        std::string zero_bs(12, '\0');
        zero_bs[3] = 16;
        if (decomp.decompress(zero_bs, out, codec, reference_profile.encoded)) {
            return {"SEC-02", "LZ4/Zstd zip-bomb & pool leak torture", false, 0, 1, "bombs",
                    "zero block_size accepted"};
        }
        ++blocked;
    }

    if (jpeg_available()) {
        std::string flat(640U * 480U * 3U, '\x20');
        if (auto j = jpeg_compress_rgb24(flat, 640, 480, {}, 80, reference_profile.encoded, pool)) {
            std::string wrong(320U * 240U * 3U, '\0');
            if (jpeg_decompress_rgb24(j->bytes, wrong, 320, 240, {}, reference_profile.encoded)) {
                return {"SEC-02", "LZ4/Zstd/JPEG zip-bomb & pool leak torture", false, 0, 1, "bombs",
                        "JPEG dimension mismatch accepted"};
            }
            ++blocked;
            std::string trunc = j->bytes.substr(0, j->bytes.size() / 2);
            std::string out(flat.size(), '\0');
            if (jpeg_decompress_rgb24(trunc, out, 640, 480, {}, reference_profile.encoded)) {
                return {"SEC-02", "LZ4/Zstd/JPEG zip-bomb & pool leak torture", false, 0, 1, "bombs",
                        "truncated JPEG accepted"};
            }
            ++blocked;
            std::string garbage(128, '\xff');
            if (jpeg_decompress_rgb24(garbage, out, 640, 480, {}, reference_profile.encoded)) {
                return {"SEC-02", "LZ4/Zstd/JPEG zip-bomb & pool leak torture", false, 0, 1, "bombs",
                        "garbage JPEG accepted"};
            }
            ++blocked;
        }
    }

    if (pool.used() != 0) {
        return {"SEC-02", "LZ4/Zstd zip-bomb & pool leak torture", false,
                static_cast<double>(pool.used()), 0.0, "bytes", "pool leaked bytes after rejection"};
    }
    return {"SEC-02", "LZ4/Zstd zip-bomb & pool leak torture", true,
            static_cast<double>(blocked), static_cast<double>(blocked), "attacks",
            "all bombs rejected and pool.used()==0"};
}

GateResult run_sec03_ledger_attacks() {
    auto prof = goyshell_profile();
    prof.credit = 16;
    prof.chunk = 4;
    const auto caps = core_capabilities | pipelined_regions_capability;
    ReservationPool tx_pool(4096);
    ReservationPool rx_pool(4096);
    TransferLedger tx(Role::Server, prof, caps, tx_pool);
    TransferLedger rx(Role::Client, prof, caps, rx_pool);

    const auto make_full = [](std::uint64_t id, std::uint64_t src) {
        std::string p;
        append(p, id);
        append(p, std::uint8_t{1});
        append(p, std::uint8_t{0});
        append(p, std::uint16_t{0});
        append(p, std::uint32_t{8});
        append(p, std::uint32_t{8});
        append(p, src);
        append(p, std::uint64_t{1});
        append(p, std::uint64_t{1});
        append(p, std::uint64_t{0});
        append(p, std::uint64_t{1});
        append(p, std::uint64_t{0});
        append(p, std::uint32_t{2});
        append(p, std::uint32_t{1});
        append(p, std::uint32_t{8});
        append(p, std::uint8_t{2});
        return p;
    };

    unsigned blocked = 0;
    const auto desc1 = make_full(1, 1);
    auto charge1 = tx_pool.reserve(std::max<std::size_t>(8, std::string{}.capacity()));
    if (tx.offer(desc1, std::move(charge1), std::string(8, 'A')) != WireError::None ||
        rx.offer(desc1) != WireError::None) {
        return {"SEC-03", "TransferLedger credit/state exploits", false, 0, 1, "attacks", "setup failed"};
    }
    if (rx.begin_chunk({1, 0, 4}) == WireError::None) {
        return {"SEC-03", "TransferLedger credit/state exploits", false, 0, 1, "attacks", "chunk admitted before ADMIT"};
    }
    ++blocked;
    (void)rx.reserve_receive(1, 0, [](const MediaOffer&) { return true; });
    (void)rx.control({Opcode::Admit, 1});
    (void)tx.control({Opcode::Admit, 1});
    if (tx.control({Opcode::CreditReturn, 1, 999}) == WireError::None || tx.available() > prof.credit) {
        return {"SEC-03", "TransferLedger credit/state exploits", false, 0, 1, "attacks", "credit inflation succeeded"};
    }
    ++blocked;
    (void)tx.begin_chunk({1, 0, 4});
    (void)tx.complete_chunk();
    (void)rx.begin_chunk({1, 0, 4});
    (void)rx.complete_chunk();
    (void)tx.begin_chunk({1, 4, 4});
    (void)tx.complete_chunk();
    (void)rx.begin_chunk({1, 4, 4});
    (void)rx.complete_chunk();
    (void)rx.free_staging(1, 8);
    (void)rx.control({Opcode::CreditReturn, 1, 8});
    (void)tx.control({Opcode::CreditReturn, 1, 8});
    (void)tx.control({Opcode::End, 1, 8});
    (void)rx.control({Opcode::End, 1, 8});
    if (rx.control({Opcode::Settled, 1, 8, MediaReason::None, MediaOutcome::Accepted}) == WireError::None) {
        return {"SEC-03", "TransferLedger credit/state exploits", false, 0, 1, "attacks", "settled before release"};
    }
    ++blocked;
    (void)tx.release_object(1);
    auto b1 = rx_pool.reserve(8);
    (void)rx.present(1, b1, [](const MediaOffer&) { return true; });
    (void)rx.release_object(1);
    (void)rx.control({Opcode::Settled, 1, 8, MediaReason::None, MediaOutcome::Accepted});
    (void)tx.control({Opcode::Settled, 1, 8, MediaReason::None, MediaOutcome::Accepted});
    const std::uint64_t cap = prof.slots;
    for (std::uint64_t slot = 2; slot <= cap + 2; ++slot) {
        auto c = tx_pool.reserve(std::max<std::size_t>(8, std::string{}.capacity()));
        if (tx.offer(make_full(slot, slot), std::move(c), std::string(8, 'B')) != WireError::None) {
            return {"SEC-03", "TransferLedger credit/state exploits", false, 0, 1, "attacks", "valid offer rejected"};
        }
    }
    for (std::uint64_t slot = 2; slot <= cap + 1; ++slot) {
        if (tx.control({Opcode::Admit, slot}) != WireError::None) {
            return {"SEC-03", "TransferLedger credit/state exploits", false, 0, 1, "attacks", "valid slot admit rejected"};
        }
    }
    if (tx.control({Opcode::Admit, cap + 2}) == WireError::None) {
        return {"SEC-03", "TransferLedger credit/state exploits", false, 0, 1, "attacks", "concurrent admitted slot exceeded cap"};
    }
    ++blocked;
    bool offer_flood_blocked = false;
    for (std::uint64_t id = cap + 3; id <= 64; ++id) {
        auto c = tx_pool.reserve(std::max<std::size_t>(8, std::string{}.capacity()));
        if (!c || tx.offer(make_full(id, id), std::move(c), std::string(8, 'D')) != WireError::None) {
            offer_flood_blocked = true;
            break;
        }
    }
    if (!offer_flood_blocked) {
        return {"SEC-03", "TransferLedger credit/state exploits", false, 0, 1, "attacks", "offer flood exceeded cap"};
    }
    ++blocked;
    ReservationPool fp_pool(64ULL * 1024 * 1024);
    auto fp_prof = goyshell_profile();
    fp_prof.slots = 4;
    const auto fp_caps = core_capabilities | pipelined_regions_capability | fast_small_push_capability;
    TransferLedger fp_rx(Role::Client, fp_prof, fp_caps, fp_pool);
    (void)fp_rx.offer(make_full(1, 99));
    (void)fp_rx.reserve_receive(1, 0, [](const MediaOffer&) { return true; });
    (void)fp_rx.control({Opcode::Admit, 1});
    (void)fp_rx.begin_chunk({1, 0, 8});
    (void)fp_rx.complete_chunk();
    (void)fp_rx.free_staging(1, 8);
    (void)fp_rx.control({Opcode::CreditReturn, 1, 8});
    (void)fp_rx.control({Opcode::End, 1, 8});
    auto fp_backing = fp_pool.reserve(8);
    (void)fp_rx.present(1, fp_backing, [](const MediaOffer&) { return true; });
    (void)fp_rx.release_object(1);
    (void)fp_rx.control({Opcode::Settled, 1, 8, MediaReason::None, MediaOutcome::Accepted});
    auto make_region = [](std::uint64_t id, std::uint64_t seq) {
        std::string b;
        append(b, id);
        append(b, std::uint8_t{2});
        append(b, std::uint8_t{0});
        append(b, std::uint16_t{0});
        append(b, std::uint32_t{8});
        append(b, std::uint32_t{8});
        append(b, std::uint64_t{99});
        append(b, std::uint64_t{1});
        append(b, std::uint64_t{1});
        append(b, seq);
        append(b, std::uint64_t{1 + seq});
        append(b, std::uint32_t{2});
        append(b, std::uint32_t{1});
        append(b, std::uint8_t{2});
        append(b, std::uint16_t{1});
        append(b, std::uint32_t{0});
        append(b, std::uint32_t{0});
        append(b, std::uint32_t{2});
        append(b, std::uint32_t{1});
        append(b, std::uint32_t{8});
        return b;
    };
    for (std::uint64_t i = 0; i < 4; ++i) {
        if (fp_rx.offer(make_region(2 + i, 1 + i)) != WireError::None) {
            return {"SEC-03", "TransferLedger credit/state exploits", false, 0, 1, "attacks", "valid fast-push rejected"};
        }
    }
    if (fp_rx.offer(make_region(6, 5)) == WireError::None) {
        return {"SEC-03", "TransferLedger credit/state exploits", false, 0, 1, "attacks", "fast-push exceeded slot cap"};
    }
    ++blocked;
    if (tx.available() != prof.credit || rx.available() != prof.credit) {
        return {"SEC-03", "TransferLedger credit/state exploits", false, 0, 1, "attacks", "credit unbalanced"};
    }
    return {"SEC-03", "TransferLedger credit/state exploits", true,
            static_cast<double>(blocked), static_cast<double>(blocked), "attacks",
            "pre-admit, credit-inflation, early-settled, slot-flood, offer-flood, fast-push-cap all blocked"};
}

GateResult run_sec04_ssh_and_launch_injection() {
    unsigned blocked = 0;
    const char* bad_dests[] = {
        "user@host;id", "user@host$(id)", "user@host`id`", "-oProxyCommand=sh",
        "user@host\nLocalForward 9999 127.0.0.1:22", "user@host|cat /etc/passwd",
        "user@host && whoami", "", "-V", "user@host space"
    };
    for (const char* d : bad_dests) {
        if (valid_ssh_destination(d)) {
            return {"SEC-04", "OpenSSH & Launch injection (CWE-78/22)", false, 0, 1, "attacks",
                    std::string("accepted hostile dest: ") + d};
        }
        ++blocked;
    }

    // Hostile LaunchRequests.
    const std::vector<LaunchRequest> bad_launches = {
        {1, false, false, false, 800, 600, "../../bin/sh", {}},
        {1, false, false, false, 800, 600, "/bin/sh", {}},
        {1, false, false, false, 800, 600, ".", {}},
        {1, false, false, false, 800, 600, "..", {}},
        {1, false, false, false, 800, 600, "xterm\nid", {}},
        {1, true, false, false, 800, 600, "relative/prog", {}},
        {1, true, false, false, 800, 600, "/usr/bin/../../../tmp/evil", {}},
        {1, true, false, false, 800, 600, "/usr/./bin/sh", {}},
        {1, true, false, false, 800, 600, "/usr/bin//sh", {}},
        {1, true, false, false, 800, 600, "/usr/bin/", {}},
        {1, true, false, false, 800, 600, "/", {}},
        {1, false, false, false, 800, 600, std::string("xterm\0id", 8), {}},
        {1, false, false, false, 800, 600, "xterm", {std::string("a\0b", 3)}},
    };
    for (const auto& req : bad_launches) {
        LaunchRequest out;
        if (parse_launch(payload_for(req), goyshell_profile(), out) == WireError::None) {
            return {"SEC-04", "OpenSSH & Launch injection (CWE-78/22)", false, 0, 1, "attacks",
                    "accepted hostile LaunchRequest"};
        }
        ++blocked;
    }

    // Hostile ssh_config smuggling.
    auto pattern = (fs::temp_directory_path() / "xgshell-sec-ssh.XXXXXX").string();
    if (!::mkdtemp(pattern.data())) throw std::runtime_error("mkdtemp failed");
    const fs::path dir(pattern);
    struct Guard {
        fs::path d;
        ~Guard() { std::error_code ec; fs::remove_all(d, ec); }
    } guard{dir};

    const char* hostile_opts[] = {
        "ProxyCommand nc %h %p\n",
        "ProxyJump bastion\n",
        "RemoteCommand /bin/sh\n",
        "LocalCommand /bin/id\n",
        "KnownHostsCommand /bin/true\n",
        "VerifyHostKeyDNS yes\n",
        "GSSAPIKeyExchange yes\n",
        "ProxyUseFdpass yes\n",
        "UserKnownHostsFile /nonexistent/known_hosts\n"
    };
    const auto kh = dir / "known_hosts";
    std::ofstream(kh) << "127.0.0.1 ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIGhostKeyFixtureOnly000000000000000000000000\n";
    for (std::size_t i = 0; i < std::size(hostile_opts); ++i) {
        const auto cfg = dir / ("cfg_" + std::to_string(i));
        std::ofstream(cfg) << "Host hostile\n  HostName 127.0.0.1\n  User fixture\n"
                           << "  " << hostile_opts[i]
                           << "  UserKnownHostsFile " << kh.string() << "\n"
                           << "  GlobalKnownHostsFile /dev/null\n";
        SshResult sres;
        auto ch = SshChannel::open("hostile", std::chrono::steady_clock::now() + std::chrono::seconds(3),
                                   sres, cfg.string());
        if (ch || (sres.status != SshStatus::Configuration && sres.status != SshStatus::Trust &&
                   sres.status != SshStatus::Route)) {
            return {"SEC-04", "OpenSSH & Launch injection (CWE-78/22)", false, 0, 1, "attacks",
                    std::string("accepted smuggled SSH config: ") + hostile_opts[i]};
        }
        ++blocked;
    }

    return {"SEC-04", "OpenSSH & Launch injection (CWE-78/22)", true,
            static_cast<double>(blocked), static_cast<double>(blocked), "attacks",
            "all dest, launch, and ssh_config smuggling blocked"};
}

GateResult run_sec05_ipc_symlink_and_quota() {
    unsigned blocked = 0;
    auto pattern = (fs::temp_directory_path() / "xgshell-sec-ipc.XXXXXX").string();
    if (!::mkdtemp(pattern.data())) throw std::runtime_error("mkdtemp failed");
    const fs::path dir(pattern);
    struct Guard {
        fs::path d;
        std::string old_xdg;
        bool had_xdg = false;
        ~Guard() {
            if (had_xdg) ::setenv("XDG_RUNTIME_DIR", old_xdg.c_str(), 1);
            else ::unsetenv("XDG_RUNTIME_DIR");
            std::error_code ec;
            fs::remove_all(d, ec);
        }
    } guard{dir, {}, false};
    if (const char* cur = std::getenv("XDG_RUNTIME_DIR")) {
        guard.had_xdg = true;
        guard.old_xdg = cur;
    }

    const auto real_target = dir / "real";
    fs::create_directories(real_target);
    ::chmod(real_target.c_str(), 0700);
    const auto link_path = dir / "xgshell";
    fs::create_directory_symlink(real_target, link_path);
    ::setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
    local::Directory ipc_dir;
    if (ipc_dir.open(true)) {
        return {"SEC-05", "IPC symlink/mode/envelope & quota abuse", false, 0, 1, "attacks",
                "opened symlinked IPC directory"};
    }
    ++blocked;
    fs::remove(link_path);

    fs::create_directories(link_path);
    ::chmod(link_path.c_str(), 0777);
    if (ipc_dir.open(true)) {
        return {"SEC-05", "IPC symlink/mode/envelope & quota abuse", false, 0, 1, "attacks",
                "opened 0777 IPC directory"};
    }
    ++blocked;

    int pair[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0) {
        std::string bogus("XGL1", 4);
        append(bogus, std::uint32_t{0xFFFFFFFFU});
        if (::write(pair[0], bogus.data(), bogus.size()) != static_cast<ssize_t>(bogus.size())) {
            ::close(pair[0]);
            ::close(pair[1]);
            return {"SEC-05", "IPC symlink/mode/envelope & quota abuse", false, 0, 1, "attacks",
                    "socketpair write failed"};
        }
        ::close(pair[0]);
        local::LaunchOptions opt;
        if (local::receive_launch(pair[1], opt, std::chrono::steady_clock::now() + std::chrono::milliseconds(200))) {
            ::close(pair[1]);
            return {"SEC-05", "IPC symlink/mode/envelope & quota abuse", false, 0, 1, "attacks",
                    "accepted oversized launch envelope"};
        }
        ::close(pair[1]);
        ++blocked;
    }

    const auto qdir = dir / "quota";
    fs::create_directories(qdir);
    ::chmod(qdir.c_str(), 0700);
    const int qfd = ::open(qdir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (qfd >= 0) {
        std::vector<std::unique_ptr<HostQuota>> held;
        for (int i = 0; i < 12; ++i) {
            auto lease = std::make_unique<HostQuota>(224, qfd);
            if (*lease) held.push_back(std::move(lease));
            else break;
        }
        const bool refused_excess = held.size() < 12;
        held.clear();
        HostQuota fresh(224, qfd);
        ::close(qfd);
        if (!refused_excess || !fresh) {
            return {"SEC-05", "IPC symlink/mode/envelope & quota abuse", false, 0, 1, "attacks",
                    "quota failed to cap or leaked after release"};
        }
        ++blocked;
    }

    return {"SEC-05", "IPC symlink/mode/envelope & quota abuse", true,
            static_cast<double>(blocked), static_cast<double>(blocked), "attacks",
            "symlink, 0777 dir, oversized envelope, and quota exhaustion all blocked"};
}

}  // namespace

int main(int argc, char** argv) {
    try {
        std::string out_dir;
        std::string revision = "goyshell";
        std::uint64_t seed = 0x584753312026ULL;
        for (int i = 1; i + 1 < argc; i += 2) {
            const std::string_view arg(argv[i]);
            if (arg == "--out-dir") out_dir = argv[i + 1];
            else if (arg == "--revision") revision = argv[i + 1];
            else if (arg == "--seed") seed = std::strtoull(argv[i + 1], nullptr, 10);
        }

        BenchReport report;
        report.suite = "security";
        report.revision = revision;
        report.environment = host_environment_summary();

        report.gates.push_back(run_sec01_wire_fuzzer(seed));
        report.gates.push_back(run_sec02_codec_bombs());
        report.gates.push_back(run_sec03_ledger_attacks());
        report.gates.push_back(run_sec04_ssh_and_launch_injection());
        report.gates.push_back(run_sec05_ipc_symlink_and_quota());

        std::cout << report.to_markdown() << '\n';
        if (!out_dir.empty()) {
            fs::create_directories(out_dir);
            (void)write_text_file(out_dir + "/summary.json", report.to_json());
            (void)write_text_file(out_dir + "/verdict.md", report.to_markdown());
        }
        return report.all_passed() ? 0 : 1;
    } catch (const std::exception& err) {
        std::cerr << "security_bench error: " << err.what() << '\n';
        return 1;
    }
}
