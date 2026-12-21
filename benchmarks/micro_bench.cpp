#include "proc_probe.hpp"
#include "stats.hpp"

#include "protocol/bytes.hpp"
#include "xgshell/audio/audio_codec.hpp"
#include "xgshell/protocol/jpeg_codec.hpp"
#include "xgshell/protocol/block_codec.hpp"
#include "xgshell/protocol/session_codec.hpp"
#include "xgshell/protocol/wire.hpp"
#include "xgshell/server/session_supervisor.hpp"
#include "xgshell/server/x11_observer.hpp"
#include "xgshell/server/damage_planner.hpp"
#include "xgshell/server/screen_capture.hpp"
#include "xgshell/server/pixel_diff.hpp"

#include <X11/Xlib.h>
#undef None
#undef Status

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace xgshell::bench;
using namespace xgshell::protocol;
using namespace xgshell::server;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

double elapsed_us(Clock::time_point start) noexcept {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

std::string make_terminal_frame(unsigned w, unsigned h) {
    std::string raw(static_cast<std::size_t>(w) * h * 3, '\x14');
    for (unsigned y = 20; y + 12 < h; y += 20) {
        for (unsigned x = 16; x < w - 16; ++x) {
            if (((x / 7) + (y / 20)) % 3 != 0) {
                const auto idx = (static_cast<std::size_t>(y) * w + x) * 3;
                raw[idx] = '\xd8';
                raw[idx + 1] = '\xe2';
                raw[idx + 2] = '\xef';
            }
        }
    }
    return raw;
}

std::string make_gradient_frame(unsigned w, unsigned h) {
    std::string raw(static_cast<std::size_t>(w) * h * 3, '\0');
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            const auto idx = (static_cast<std::size_t>(y) * w + x) * 3;
            raw[idx] = static_cast<char>((x * 255) / std::max(1U, w));
            raw[idx + 1] = static_cast<char>((y * 255) / std::max(1U, h));
            raw[idx + 2] = static_cast<char>(((x + y) * 127) / std::max(1U, w + h));
        }
    }
    return raw;
}

std::string make_noise_frame(std::size_t bytes, std::uint64_t seed) {
    std::string raw(bytes, '\0');
    std::mt19937_64 rng(seed);
    std::size_t i = 0;
    while (i + 8 <= bytes) {
        const auto v = rng();
        std::memcpy(raw.data() + i, &v, 8);
        i += 8;
    }
    for (; i < bytes; ++i) raw[i] = static_cast<char>(rng() & 0xff);
    return raw;
}

std::string sample_offer_payload() {
    std::string p;
    append(p, std::uint64_t{7});
    append(p, std::uint8_t{2});
    append(p, std::uint8_t{2});
    append(p, std::uint16_t{0});
    append(p, std::uint32_t{4096});
    append(p, std::uint32_t{60000});
    append(p, std::uint64_t{1});
    append(p, std::uint64_t{1});
    append(p, std::uint64_t{1});
    append(p, std::uint64_t{3});
    append(p, std::uint64_t{9});
    append(p, std::uint32_t{1920});
    append(p, std::uint32_t{1080});
    append(p, std::uint8_t{1});
    append(p, std::uint16_t{2});
    append(p, std::uint32_t{0});
    append(p, std::uint32_t{0});
    append(p, std::uint32_t{100});
    append(p, std::uint32_t{100});
    append(p, std::uint32_t{300});
    append(p, std::uint32_t{1820});
    append(p, std::uint32_t{980});
    append(p, std::uint32_t{100});
    append(p, std::uint32_t{100});
    append(p, std::uint32_t{300});
    return p;
}

std::string sample_input_payload() {
    std::string p;
    append(p, std::uint64_t{42});
    append(p, std::uint64_t{1});
    append(p, std::uint64_t{1});
    append(p, std::uint64_t{5});
    append(p, std::uint8_t{1});
    append(p, std::uint8_t{1});
    append(p, std::uint16_t{0});
    append(p, std::uint32_t{100});
    append(p, std::uint32_t{200});
    append(p, std::uint64_t{42});
    append(p, std::uint16_t{38});
    append(p, std::uint32_t{0x0061});
    append(p, std::uint32_t{1});
    append(p, std::uint8_t{0});
    return p;
}

void bench_wire_parse(BenchReport& report) {
    const auto offer = sample_offer_payload();
    const auto input = sample_input_payload();
    const auto caps = core_capabilities | lz4_capability | zstd_capability | pipelined_regions_capability;
    const auto prof = goyshell_profile();

    for (int w = 0; w < 500; ++w) {
        auto a = parse_offer(offer, prof, caps);
        auto b = parse_input(input);
        do_not_optimize(a);
        do_not_optimize(b);
    }

    SampleSeries offer_us;
    SampleSeries input_us;
    offer_us.reserve(5000);
    input_us.reserve(5000);
    for (int i = 0; i < 5000; ++i) {
        const auto t0 = Clock::now();
        auto a = parse_offer(offer, prof, caps);
        do_not_optimize(a);
        offer_us.record(elapsed_us(t0));

        const auto t1 = Clock::now();
        auto b = parse_input(input);
        do_not_optimize(b);
        input_us.record(elapsed_us(t1));
    }

    const auto oq = offer_us.raw_summary();
    const auto iq = input_us.raw_summary();
    const double worst_p99 = std::max(oq.p99, iq.p99);

    ScenarioResult sc;
    sc.name = "M3_wire_parse";
    sc.profile = "micro";
    sc.raw_latency = oq;
    sc.co_latency = iq;
    sc.metrics["offer_p99_us"] = oq.p99;
    sc.metrics["input_p99_us"] = iq.p99;
    sc.detail = "parse_offer + parse_input 5000 iters (us)";
    report.scenarios.push_back(sc);
    report.gates.push_back({
        "PERF-01", "Wire v1 parse_offer/parse_input p99",
        worst_p99 <= 20.0, worst_p99, 20.0, "us",
        "offer=" + std::to_string(oq.p99) + "us input=" + std::to_string(iq.p99) + "us"
    });
}

void bench_damage_planner(BenchReport& report) {
    std::vector<Rect> burst64;
    burst64.reserve(64);
    for (int i = 0; i < 64; ++i) {
        burst64.push_back({(i * 29) % 1800, (i * 17) % 1000, 48, 24});
    }
    for (int w = 0; w < 200; ++w) {
        auto p = plan_damage(burst64, 1920, 1080);
        do_not_optimize(p.rects.size());
    }
    SampleSeries plan_us;
    plan_us.reserve(2000);
    for (int i = 0; i < 2000; ++i) {
        const auto t0 = Clock::now();
        auto p = plan_damage(burst64, 1920, 1080);
        do_not_optimize(p.rects.size());
        plan_us.record(elapsed_us(t0));
    }
    const auto pq = plan_us.raw_summary();

    const std::vector<Rect> corners{{0, 0, 100, 100}, {1820, 980, 100, 100}};
    const auto corner_plan = plan_damage(corners, 1920, 1080);
    std::uint64_t planned_px = 0;
    for (const auto& r : corner_plan.rects) planned_px += static_cast<std::uint64_t>(r.width) * r.height;
    const double bbox_px = 1920.0 * 1080.0;
    const double saved_pct = (1.0 - static_cast<double>(planned_px) / bbox_px) * 100.0;

    ScenarioResult sc;
    sc.name = "M2_damage_planner";
    sc.profile = "micro";
    sc.raw_latency = pq;
    sc.co_latency = pq;
    sc.metrics["corner_rects"] = static_cast<double>(corner_plan.rects.size());
    sc.metrics["corner_bytes_saved_pct"] = saved_pct;
    sc.detail = "64-rect burst p99 (us) + 1080p opposite corners";
    report.scenarios.push_back(sc);

    report.gates.push_back({
        "PERF-02", "plan_damage 64-rect burst p99",
        pq.p99 <= 100.0, pq.p99, 100.0, "us", "2000 samples after warm-up"
    });
    report.gates.push_back({
        "PERF-03", "Sparse disjoint 100x100x2 on 1080p byte savings",
        corner_plan.kind == DamagePlan::Kind::Regions && corner_plan.rects.size() == 2 && saved_pct >= 98.0,
        saved_pct, 98.0, "%", "rects=" + std::to_string(corner_plan.rects.size())
    });

    // Measure pure AVX2 BGRX32 pixel diff across a full 1080p window with a 24x24 change.
    std::vector<std::uint8_t> shadow(1920ULL * 1080ULL * 4ULL, 0x20);
    std::vector<std::uint8_t> patch = shadow;
    for (unsigned y = 44; y < 68; ++y) {
        for (unsigned x = 120; x < 144; ++x) {
            patch[(static_cast<std::size_t>(y) * 1920U + x) * 4U + 1U] = 0xee;
        }
    }
    for (int w = 0; w < 5; ++w) {
        auto r = diff_bgrx32_exact(shadow, patch, 1920U * 4U, 1920, 1080, {0, 0, 1920, 1080}, true);
        do_not_optimize(r.size());
    }
    SampleSeries diff_us;
    diff_us.reserve(60);
    for (int i = 0; i < 60; ++i) {
        const auto t0 = Clock::now();
        auto r = diff_bgrx32_exact(shadow, patch, 1920U * 4U, 1920, 1080, {0, 0, 1920, 1080}, true);
        do_not_optimize(r.size());
        diff_us.record(elapsed_us(t0));
    }
    const auto dq = diff_us.raw_summary();
    ScenarioResult dsc;
    dsc.name = "M2_pixel_diff_1080p";
    dsc.profile = "micro";
    dsc.passed = dq.p99 <= 2000.0;
    dsc.raw_latency = dq;
    dsc.co_latency = dq;
    dsc.detail = "pure 1080p BGRX32 AVX2 exact pixel diff (us)";
    report.scenarios.push_back(dsc);
    report.gates.push_back({
        "PERF-18", "Pure 1080p AVX2 pixel diff p99",
        dq.p99 <= 2000.0, dq.p99, 2000.0, "us",
        "p50=" + std::to_string(dq.p50) + "us p95=" + std::to_string(dq.p95) + "us"
    });

    // Measure 60fps 1080p video diff + damage plan (720p active video + 240 scattered UI tiles).
    std::vector<std::uint8_t> vpatch = shadow;
    for (unsigned y = 180; y < 900; ++y) {
        for (unsigned x = 200; x < 1480; ++x) {
            vpatch[(static_cast<std::size_t>(y) * 1920U + x) * 4U + 2U] = static_cast<std::uint8_t>((x ^ y) & 0xFFU);
        }
    }
    for (unsigned i = 0; i < 60; ++i) {
        const unsigned bx = 40U + (i % 15U) * 120U;
        const unsigned by = 24U + (i / 15U) * 32U;
        for (unsigned dy = 0; dy < 12; ++dy) {
            for (unsigned dx = 0; dx < 24; ++dx) {
                vpatch[(static_cast<std::size_t>(by + dy) * 1920U + (bx + dx)) * 4U] = 0xdd;
            }
        }
    }
    for (int w = 0; w < 3; ++w) {
        auto r = diff_bgrx32_exact(shadow, vpatch, 1920U * 4U, 1920, 1080, {0, 0, 1920, 1080}, true);
        DamageMergePolicy vp;
        vp.max_regions = 12; vp.free_merge_pixels = 4096; vp.max_waste_percent = 15; vp.full_coverage_percent = 80;
        auto p = plan_damage(r, 1920, 1080, vp);
        do_not_optimize(p.rects.size());
    }
    SampleSeries vdiff_us;
    vdiff_us.reserve(40);
    std::size_t video_rects = 0;
    for (int i = 0; i < 40; ++i) {
        const auto t0 = Clock::now();
        auto r = diff_bgrx32_exact(shadow, vpatch, 1920U * 4U, 1920, 1080, {0, 0, 1920, 1080}, true);
        DamageMergePolicy vp;
        vp.max_regions = 12; vp.free_merge_pixels = 4096; vp.max_waste_percent = 15; vp.full_coverage_percent = 80;
        auto p = plan_damage(r, 1920, 1080, vp);
        video_rects = p.rects.size();
        do_not_optimize(video_rects);
        vdiff_us.record(elapsed_us(t0));
    }
    const auto vq = vdiff_us.raw_summary();
    ScenarioResult vsc;
    vsc.name = "M2_video_dirty_1080p";
    vsc.profile = "micro";
    vsc.passed = vq.p99 <= 2500.0 && video_rects > 0 && video_rects <= 12;
    vsc.raw_latency = vq;
    vsc.co_latency = vq;
    vsc.metrics["video_rects"] = static_cast<double>(video_rects);
    vsc.detail = "1080p 720p-video + 60-UI-fragment diff + coarse plan (us)";
    report.scenarios.push_back(vsc);
}

void bench_codecs(BenchReport& report) {
    struct Workload {
        const char* name = nullptr;
        std::string raw;
        int iters = 0;
        bool small_gate = false;
    };
    std::vector<Workload> workloads;
    workloads.push_back({"1080p_terminal", make_terminal_frame(1920, 1080), 30, false});
    workloads.push_back({"1080p_gradient", make_gradient_frame(1920, 1080), 30, false});
    workloads.push_back({"1080p_noise_raw_fallback", make_noise_frame(1920U * 1080U * 3U, 1337), 15, false});
    workloads.push_back({"4k_max_rgba32", make_terminal_frame(3840, 2160) + std::string(3840U * 2160U, '\xff'), 8, false});
    workloads.push_back({"small_64k_region", make_terminal_frame(160, 130), 300, true});
    workloads.push_back({"disjoint_100x100x2", make_terminal_frame(200, 100), 300, true});

    ReservationPool pool(160ULL * 1024 * 1024);
    BlockCompressor comp;
    BlockDecompressor decomp;
    double worst_small_decode_p99 = 0.0;

    for (const auto& wl : workloads) {
        const unsigned ch = std::string_view(wl.name).find("rgba32") != std::string_view::npos ? 4U : 3U;
        for (MediaCodec codec : {MediaCodec::Lz4, MediaCodec::Zstd, MediaCodec::ZstdDelta}) {
            if (codec == MediaCodec::Lz4 && !lz4_available()) continue;
            if ((codec == MediaCodec::Zstd || codec == MediaCodec::ZstdDelta) && !zstd_available()) continue;
            const std::string cname = codec == MediaCodec::ZstdDelta ? "zstd_delta"
                : codec == MediaCodec::Zstd ? "zstd" : "lz4";

            auto first = comp.compress(wl.raw, reference_profile.encoded, pool, codec, ch);
            if (!first) {
                ScenarioResult sc;
                sc.name = std::string("M1_codec_") + wl.name + "_" + cname;
                sc.profile = "micro";
                sc.metrics["raw_fallback"] = 1.0;
                sc.metrics["raw_bytes"] = static_cast<double>(wl.raw.size());
                sc.detail = "fell back to raw (incompressible)";
                report.scenarios.push_back(sc);
                continue;
            }
            std::string decoded(wl.raw.size(), '\0');
            for (int w = 0; w < 5; ++w) {
                auto enc = comp.compress(wl.raw, reference_profile.encoded, pool, codec, ch);
                do_not_optimize(enc);
                const bool ok = decomp.decompress(first->bytes, decoded, codec, reference_profile.encoded);
                do_not_optimize(ok);
            }

            SampleSeries enc_us;
            SampleSeries dec_us;
            enc_us.reserve(static_cast<std::size_t>(wl.iters));
            dec_us.reserve(static_cast<std::size_t>(wl.iters));
            bool exact = true;
            for (int i = 0; i < wl.iters; ++i) {
                const auto t0 = Clock::now();
                auto enc = comp.compress(wl.raw, reference_profile.encoded, pool, codec, ch);
                enc_us.record(elapsed_us(t0));
                if (!enc) { exact = false; break; }

                const auto t1 = Clock::now();
                const bool ok = decomp.decompress(enc->bytes, decoded, codec, reference_profile.encoded);
                dec_us.record(elapsed_us(t1));
                if (!ok || decoded != wl.raw) { exact = false; break; }
            }

            const auto eq = enc_us.raw_summary();
            const auto dq = dec_us.raw_summary();
            if (wl.small_gate) worst_small_decode_p99 = std::max(worst_small_decode_p99, dq.p99);

            const double raw_mib = static_cast<double>(wl.raw.size()) / (1024.0 * 1024.0);
            ScenarioResult sc;
            sc.name = std::string("M1_codec_") + wl.name + "_" + cname;
            sc.profile = "micro";
            sc.passed = exact && pool.used() == first->charge.bytes();
            sc.raw_latency = dq;
            sc.co_latency = eq;
            sc.metrics["raw_bytes"] = static_cast<double>(wl.raw.size());
            sc.metrics["encoded_bytes"] = static_cast<double>(first->bytes.size());
            sc.metrics["ratio"] = static_cast<double>(wl.raw.size()) / static_cast<double>(first->bytes.size());
            sc.metrics["enc_mib_s"] = eq.p50 > 0.0 ? raw_mib / (eq.p50 / 1e6) : 0.0;
            sc.metrics["dec_mib_s"] = dq.p50 > 0.0 ? raw_mib / (dq.p50 / 1e6) : 0.0;
            sc.detail = "enc=" + std::to_string(first->bytes.size()) + "B ratio=" +
                std::to_string(static_cast<int>(sc.metrics["ratio"])) + "x (dec p50/p99, enc CO p99)";
            report.scenarios.push_back(sc);
        }
    }

    report.gates.push_back({
        "PERF-04", "Small-region (<=64 KiB) LZ4/Zstd decode p99",
        worst_small_decode_p99 <= 500.0, worst_small_decode_p99, 500.0, "us",
        "max p99 across LZ4 and Zstd small-region workloads"
    });
    double fourk_lz4_enc_p99 = 0.0;
    double grad_delta_dec_p50 = 0.0;
    for (const auto& sc : report.scenarios) {
        if (sc.name == "M1_codec_4k_max_rgba32_lz4") fourk_lz4_enc_p99 = sc.co_latency.p99;
        if (sc.name == "M1_codec_1080p_gradient_zstd_delta") grad_delta_dec_p50 = sc.raw_latency.p50;
    }
    if (fourk_lz4_enc_p99 > 0.0 && grad_delta_dec_p50 > 0.0) {
        report.gates.push_back({
            "PERF-17", "4K parallel LZ4 encode & 1080p ZstdDelta decode",
            fourk_lz4_enc_p99 <= 4000.0 && grad_delta_dec_p50 <= 2000.0,
            grad_delta_dec_p50, 2000.0, "us",
            "4k_lz4_enc_p99=" + std::to_string(fourk_lz4_enc_p99) + "us 1080p_grad_dec_p50=" +
                std::to_string(grad_delta_dec_p50) + "us"
        });
    }
}

void bench_ledger_4k_credit(BenchReport& report) {
    const auto run_credit = [&](std::uint32_t credit_bytes, const char* label) {
        auto prof = goyshell_profile();
        prof.credit = credit_bytes;
        ReservationPool tx_pool(128ULL * 1024 * 1024);
        ReservationPool rx_pool(128ULL * 1024 * 1024);
        SessionCodec server(Role::Server, {core_capabilities, core_capabilities, prof});
        SessionCodec client(Role::Client, {core_capabilities, core_capabilities, prof});
        std::string frame;
        if (server.send_hello(frame) != WireError::None || client.receive(frame) != WireError::None ||
            client.send_selection(frame) != WireError::None || server.receive(frame) != WireError::None ||
            server.send_ack(frame) != WireError::None || client.receive(frame) != WireError::None ||
            server.enable_transfers(tx_pool) != WireError::None ||
            client.enable_transfers(rx_pool) != WireError::None) {
            throw std::runtime_error("ledger bench handshake failed");
        }
        LaunchRequest launch{1, false, false, false, 3840, 2160, "bench", {}};
        (void)client.send(Opcode::Launch, payload_for(launch), frame);
        (void)server.receive(frame);
        for (std::uint16_t s = 3; s <= 5; ++s) {
            std::string p;
            append(p, launch.request);
            append(p, s);
            append(p, std::uint16_t{0});
            (void)server.send(Opcode::Stage, p, frame);
            (void)client.receive(frame);
        }

        const std::uint32_t size = 3840U * 2160U * 4U;
        std::string desc;
        append(desc, std::uint64_t{1});
        append(desc, std::uint8_t{1});
        append(desc, std::uint8_t{0});
        append(desc, std::uint16_t{0});
        append(desc, size);
        append(desc, size);
        append(desc, std::uint64_t{1});
        append(desc, std::uint64_t{1});
        append(desc, std::uint64_t{1});
        append(desc, std::uint64_t{0});
        append(desc, std::uint64_t{1});
        append(desc, std::uint64_t{0});
        append(desc, std::uint32_t{3840});
        append(desc, std::uint32_t{2160});
        append(desc, std::uint32_t{3840U * 4U});
        append(desc, std::uint8_t{2});

        std::string payload(size, '\x2a');
        auto charge = tx_pool.reserve(payload.capacity());
        const auto t0 = Clock::now();
        (void)server.send_offer(desc, std::move(charge), std::move(payload), frame);
        (void)client.receive(frame);
        (void)client.transfers()->reserve_receive(1, 0, [](const MediaOffer&) { return true; });
        (void)client.send_transfer({Opcode::Admit, 1}, frame);
        (void)server.receive(frame);

        std::size_t copied = 0;
        FrameSink sink;
        sink.begin_chunk = [](const ChunkPrefix&) { return WireError::None; };
        sink.chunk_data = [&](std::string_view data, bool) {
            copied += data.size();
            return WireError::None;
        };
        while (copied < size) {
            std::string_view selected;
            if (server.select_chunk(1, selected) != WireError::None) break;
            if (client.receive(selected, sink) != WireError::None) break;
            (void)server.chunk_written();
            if (server.transfers()->available() < prof.chunk || copied == size) {
                (void)client.send_transfer({Opcode::CreditReturn, 1, static_cast<std::uint32_t>(copied)}, frame);
                (void)server.receive(frame);
            }
        }
        (void)server.send_transfer({Opcode::End, 1, size}, frame);
        (void)client.receive(frame);
        (void)server.transfers()->release_object(1);
        auto backing = rx_pool.reserve(size);
        (void)client.transfers()->present(1, backing, [](const MediaOffer&) { return true; });
        (void)client.transfers()->release_object(1);
        (void)client.send_transfer({Opcode::Settled, 1, size, MediaReason::None, MediaOutcome::Accepted}, frame);
        (void)server.receive(frame);
        const double ms = elapsed_us(t0) / 1000.0;
        const bool ok = copied == size && server.transfers()->available() == credit_bytes &&
                        client.transfers()->available() == credit_bytes;

        ScenarioResult sc;
        sc.name = std::string("M3_ledger_4k_") + label;
        sc.profile = "micro";
        sc.passed = ok;
        sc.metrics["elapsed_ms"] = ms;
        sc.metrics["mib_s"] = ms > 0.0 ? (static_cast<double>(size) / (1024.0 * 1024.0)) / (ms / 1000.0) : 0.0;
        sc.detail = "3840x2160 RGBA32 through rolling credit window";
        report.scenarios.push_back(sc);
    };

    run_credit(131072, "credit_128k");
    run_credit(2097152, "credit_2m");
}

void bench_xvfb_capture(BenchReport& report) {
    auto pattern = (fs::temp_directory_path() / "xgshell-bench-cap.XXXXXX").string();
    if (!::mkdtemp(pattern.data())) throw std::runtime_error("mkdtemp failed");
    const fs::path dir(pattern);
    struct Guard {
        fs::path d;
        ~Guard() { std::error_code ec; fs::remove_all(d, ec); }
    } guard{dir};

    xgshell::common::SessionResources res;
    res.runtime_directory = (dir / "xgshell-display").string();
    res.xauthority = res.runtime_directory + "/authority";
    res.wm_config = res.runtime_directory + "/openbox.xml";
    res.private_wm_config = true;
    xgshell::server::SessionSupervisor sup(res);
    std::string sup_err;
    if (!sup.start_xvfb(1920, 1080, 24, &sup_err) || !sup.wait_for_x_ready(3000, &sup_err) ||
        !sup.start_openbox(&sup_err) || !sup.wait_for_wm_ready(3000, &sup_err)) {
        throw std::runtime_error("start private Xvfb for capture microbench: " + sup_err);
    }
    ::setenv("XAUTHORITY", sup.resources().xauthority.c_str(), 1);
    Display* app_disp = XOpenDisplay(sup.resources().display.c_str());
    if (!app_disp) throw std::runtime_error("open fixture display");
    const Window win = XCreateSimpleWindow(app_disp, DefaultRootWindow(app_disp), 0, 0, 1920, 1080, 0, 0, 0x102030);
    XStoreName(app_disp, win, "CaptureBench");
    XMapWindow(app_disp, win);
    XSync(app_disp, False);

    auto obs = X11WindowObserver::open(sup.resources().display.c_str());
    if (!obs) throw std::runtime_error("connect observer");
    std::uint64_t lid = 0;
    std::uint64_t epoch = 0;
    for (int i = 0; i < 80 && !lid; ++i) {
        (void)obs->poll();
        for (const auto& rec : obs->registry().live_records()) {
            if (rec.observation.xid == win && rec.observation.mapped && rec.state == WindowState::Normal) {
                lid = rec.lifetime_id;
                epoch = rec.geometry_epoch;
            }
        }
        if (!lid) std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    if (!lid) throw std::runtime_error("benchmark window not discovered");

    ReservationPool pool(128ULL * 1024 * 1024);
    CaptureStatus cap_status{};
    auto cap = FullCapture::open(*obs, pool, cap_status);
    if (!cap) throw std::runtime_error("open capture");
    (void)cap->track_damage(lid, epoch);
    const GC gc = XCreateGC(app_disp, win, 0, nullptr);

    for (auto pref : {ReadPreference::PreferSharedMemory, ReadPreference::GetImageOnly}) {
        const char* mode = pref == ReadPreference::PreferSharedMemory ? "shm" : "fallback";
        SampleSeries full_us;
        SampleSeries sparse_us;
        for (int i = 0; i < 20; ++i) {
            const auto t0 = Clock::now();
            auto res_full = cap->capture(lid, epoch, pref);
            const double dt = elapsed_us(t0);
            if (i >= 3 && res_full.image) full_us.record(dt);
        }
        for (int i = 0; i < 40; ++i) {
            XSetForeground(app_disp, gc, static_cast<unsigned long>(0x204000 + i * 3));
            XFillRectangle(app_disp, win, gc, 0, 0, 100, 100);
            XSetForeground(app_disp, gc, static_cast<unsigned long>(0x402000 + i * 5));
            XFillRectangle(app_disp, win, gc, 1820, 980, 100, 100);
            XSync(app_disp, False);
            (void)obs->poll();
            const auto t0 = Clock::now();
            auto res_delta = cap->capture_changes(lid, epoch);
            const double dt = elapsed_us(t0);
            if (i >= 5 && res_delta.image) sparse_us.record(dt);
        }
        ScenarioResult sc;
        sc.name = std::string("M4_xvfb_capture_") + mode;
        sc.profile = "micro";
        sc.passed = full_us.raw_size() > 0 && sparse_us.raw_size() > 0 && pool.used() == 0;
        sc.raw_latency = sparse_us.raw_summary();
        sc.co_latency = full_us.raw_summary();
        sc.detail = "sparse 100x100x2 in raw_latency (us), full 1080p in co_latency (us)";
        report.scenarios.push_back(sc);
    }

    // Measure browser-style full-window 1080p blit when only a 24x24 icon actually changed.
    {
        XSetForeground(app_disp, gc, 0x102030);
        XFillRectangle(app_disp, win, gc, 0, 0, 1920, 1080);
        XSync(app_disp, False);
        (void)obs->poll();
        auto base = cap->capture(lid, epoch, ReadPreference::PreferSharedMemory);
        SampleSeries blit_us;
        std::size_t emitted_bytes = 0;
        for (int i = 0; i < 30; ++i) {
            XSetForeground(app_disp, gc, 0x102030);
            XFillRectangle(app_disp, win, gc, 0, 0, 1920, 1080);
            XSetForeground(app_disp, gc, static_cast<unsigned long>(0x30aa40 + i * 7));
            XFillRectangle(app_disp, win, gc, 120, 44, 24, 24);
            XSync(app_disp, False);
            (void)obs->poll();
            const auto t0 = Clock::now();
            auto delta = cap->capture_changes(lid, epoch);
            const double dt = elapsed_us(t0);
            if (i >= 3 && delta.image) {
                blit_us.record(dt);
                emitted_bytes = delta.image->pixels().size();
            }
        }
        const auto bq = blit_us.raw_summary();
        const double full_bytes = 1920.0 * 1080.0 * 3.0;
        const double saved_pct = emitted_bytes > 0 ? (1.0 - static_cast<double>(emitted_bytes) / full_bytes) * 100.0 : 0.0;
        ScenarioResult sc;
        sc.name = "M4_browser_full_blit_diff";
        sc.profile = "micro";
        sc.passed = base.image && emitted_bytes == 24U * 24U * 3U && saved_pct >= 99.0;
        sc.raw_latency = bq;
        sc.co_latency = bq;
        sc.metrics["emitted_bytes"] = static_cast<double>(emitted_bytes);
        sc.metrics["bytes_saved_pct"] = saved_pct;
        sc.detail = "1080p full-window repaint with 24x24 icon change (us)";
        report.scenarios.push_back(sc);
        report.gates.push_back({
            "PERF-14", "1080p browser full-blit pixel diff savings",
            sc.passed && bq.p50 <= 5000.0 && bq.p95 <= 6000.0, saved_pct, 99.0, "%",
            "emitted=" + std::to_string(emitted_bytes) + "B p50=" + std::to_string(bq.p50) +
                "us p95=" + std::to_string(bq.p95) + "us"
        });
    }

    // Sustained 60Hz-style browser torture: alternating two 16x16 moving badges and identical redraws.
    {
        XSetForeground(app_disp, gc, 0x102030);
        XFillRectangle(app_disp, win, gc, 0, 0, 1920, 1080);
        XSync(app_disp, False);
        (void)obs->poll();
        auto base = cap->capture(lid, epoch, ReadPreference::PreferSharedMemory);
        SampleSeries active_us;
        unsigned false_positives = 0;
        unsigned exact_matches = 0;
        unsigned last_color = 0x208840;
        for (int i = 0; i < 90; ++i) {
            XSetForeground(app_disp, gc, 0x102030);
            XFillRectangle(app_disp, win, gc, 0, 0, 1920, 1080);
            const bool idle_repaint = (i % 3) == 2;
            if (!idle_repaint) last_color = static_cast<unsigned>(0x208840 + i * 7 + 1);
            XSetForeground(app_disp, gc, last_color);
            XFillRectangle(app_disp, win, gc, 40, 24, 16, 16);
            XFillRectangle(app_disp, win, gc, 900, 600, 16, 16);
            XSync(app_disp, False);
            (void)obs->poll();
            const auto t0 = Clock::now();
            auto delta = cap->capture_changes(lid, epoch);
            const double dt = elapsed_us(t0);
            if (idle_repaint) {
                if (delta.image) ++false_positives;
            } else if (delta.image) {
                if (i >= 6) active_us.record(dt);
                if (delta.image->regions().size() == 2 && delta.image->pixels().size() == 2U * 16U * 16U * 3U) {
                    ++exact_matches;
                }
            }
        }
        const bool had_base = static_cast<bool>(base.image);
        base.image.reset();
        const auto aq = active_us.raw_summary();
        const bool ok = had_base && false_positives == 0 && exact_matches == 60 &&
                        pool.used() == 0 && aq.p50 <= 5000.0 && aq.p95 <= 6000.0;
        ScenarioResult sc;
        sc.name = "M4_browser_60hz_torture";
        sc.profile = "micro";
        sc.passed = ok;
        sc.raw_latency = aq;
        sc.co_latency = aq;
        sc.metrics["false_positives"] = false_positives;
        sc.metrics["exact_matches"] = exact_matches;
        sc.detail = "90 full-window 1080p blits (60 dual-badge + 30 noop) (us)";
        report.scenarios.push_back(sc);
        report.gates.push_back({
            "PERF-15", "1080p browser sustained full-blit accuracy & p95",
            ok, aq.p95, 6000.0, "us",
            "exact=" + std::to_string(exact_matches) + "/60 false_pos=" + std::to_string(false_positives) +
                " p50=" + std::to_string(aq.p50) + "us"
        });
    }

    // Terminal backspace line-clear with nearby cursor 12px away must stay two exact 8x16 boxes.
    {
        XSetForeground(app_disp, gc, 0x102030);
        XFillRectangle(app_disp, win, gc, 0, 0, 1920, 1080);
        XSync(app_disp, False);
        (void)obs->poll();
        auto base = cap->capture(lid, epoch, ReadPreference::PreferSharedMemory);
        SampleSeries term_us;
        unsigned exact_term = 0;
        for (int i = 0; i < 30; ++i) {
            XSetForeground(app_disp, gc, 0x102030);
            XFillRectangle(app_disp, win, gc, 80, 120, 1800, 16);
            XSetForeground(app_disp, gc, static_cast<unsigned long>(0xe0d020 + i * 5));
            XFillRectangle(app_disp, win, gc, 80, 120, 8, 16);
            XFillRectangle(app_disp, win, gc, 100, 120, 8, 16);
            XSync(app_disp, False);
            (void)obs->poll();
            const auto t0 = Clock::now();
            auto delta = cap->capture_changes(lid, epoch);
            const double dt = elapsed_us(t0);
            if (delta.image) {
                if (i >= 3) term_us.record(dt);
                if (delta.image->regions().size() == 2 &&
                    delta.image->regions()[0] == Rect{80, 120, 8, 16} &&
                    delta.image->regions()[1] == Rect{100, 120, 8, 16}) {
                    ++exact_term;
                }
            }
        }
        const auto tq = term_us.raw_summary();
        const bool ok = base.image && exact_term == 30 && tq.p99 <= 500.0;
        ScenarioResult sc;
        sc.name = "M4_terminal_backspace_precision";
        sc.profile = "micro";
        sc.passed = ok;
        sc.raw_latency = tq;
        sc.co_latency = tq;
        sc.metrics["exact_runs"] = exact_term;
        sc.detail = "1800x16 row clear with 8x16 glyph + 12px-gap cursor (us)";
        report.scenarios.push_back(sc);
        report.gates.push_back({
            "PERF-16", "Terminal row-clear tight 8x16 dual-box accuracy",
            ok, tq.p99, 500.0, "us",
            "exact=" + std::to_string(exact_term) + "/30 p50=" + std::to_string(tq.p50) + "us"
        });
    }

    XFreeGC(app_disp, gc);
    XCloseDisplay(app_disp);
    (void)sup.stop_ordered(1000, 1000);
    (void)sup.cleanup_owned_files();
}

void bench_audio_and_video(BenchReport& report) {
    using namespace xgshell::audio;

    std::vector<std::int16_t> music(static_cast<std::size_t>(default_frame_samples) * 2U);
    for (std::uint16_t i = 0; i < default_frame_samples; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(default_sample_rate);
        music[i * 2U] = static_cast<std::int16_t>(
            (std::sin(2.0 * 3.1415926535 * 440.0 * t) * 0.6 +
             std::sin(2.0 * 3.1415926535 * 1320.0 * t) * 0.3) * 20000.0);
        music[i * 2U + 1U] = static_cast<std::int16_t>(
            (std::sin(2.0 * 3.1415926535 * 554.37 * t) * 0.6 +
             std::sin(2.0 * 3.1415926535 * 880.0 * t) * 0.3) * 18000.0);
    }

    if (opus_runtime_available()) {
        AudioEncoder enc(default_sample_rate, 2, false, default_stereo_bitrate);
        AudioDecoder dec(default_sample_rate, 2);
        SampleSeries opus_us;
        opus_us.reserve(200);
        EncodedAudio pkt;
        std::vector<std::int16_t> out;
        std::size_t encoded_bytes = 0;
        for (int i = 0; i < 220; ++i) {
            const auto t0 = Clock::now();
            const bool ok = enc.encode(music.data(), default_frame_samples, pkt) &&
                            dec.decode(pkt.codec, pkt.bytes, default_frame_samples, out);
            const auto t1 = Clock::now();
            if (!ok) throw std::runtime_error("Opus benchmark roundtrip failed");
            encoded_bytes = pkt.bytes.size();
            if (i >= 20) opus_us.record(std::chrono::duration<double, std::micro>(t1 - t0).count());
        }
        const auto q = opus_us.raw_summary();
        const double saved_pct = 100.0 * (1.0 - static_cast<double>(encoded_bytes) / (music.size() * 2.0));
        ScenarioResult sc;
        sc.name = "M5_audio_opus_10ms";
        sc.profile = "micro";
        sc.passed = q.p99 <= 500.0;
        sc.raw_latency = q;
        sc.co_latency = q;
        sc.metrics["encoded_bytes"] = static_cast<double>(encoded_bytes);
        sc.metrics["saved_pct"] = saved_pct;
        sc.detail = "48kHz stereo 10ms Opus 160kbps encode+decode (us)";
        report.scenarios.push_back(sc);
        report.gates.push_back({
            "PERF-19", "48kHz stereo 10ms Opus encode+decode p99 <= 500 us",
            sc.passed, q.p99, 500.0, "us",
            "p50=" + std::to_string(q.p50) + "us bytes=" + std::to_string(encoded_bytes) +
                " (" + std::to_string(saved_pct) + "% saved)"
        });
    }

    {
        AudioEncoder enc(default_sample_rate, 2, true, 0);
        AudioDecoder dec(default_sample_rate, 2);
        SampleSeries ll_us;
        ll_us.reserve(200);
        EncodedAudio pkt;
        std::vector<std::int16_t> out;
        std::size_t encoded_bytes = 0;
        bool exact = true;
        for (int i = 0; i < 220; ++i) {
            const auto t0 = Clock::now();
            const bool ok = enc.encode(music.data(), default_frame_samples, pkt) &&
                            dec.decode(pkt.codec, pkt.bytes, default_frame_samples, out);
            const auto t1 = Clock::now();
            if (!ok || out != music) exact = false;
            encoded_bytes = pkt.bytes.size();
            if (i >= 20) ll_us.record(std::chrono::duration<double, std::micro>(t1 - t0).count());
        }
        const auto q = ll_us.raw_summary();
        const double saved_pct = 100.0 * (1.0 - static_cast<double>(encoded_bytes) / (music.size() * 2.0));
        ScenarioResult sc;
        sc.name = "M5_audio_lossless_10ms";
        sc.profile = "micro";
        sc.passed = exact && q.p99 <= 300.0;
        sc.raw_latency = q;
        sc.co_latency = q;
        sc.metrics["encoded_bytes"] = static_cast<double>(encoded_bytes);
        sc.metrics["saved_pct"] = saved_pct;
        sc.detail = "48kHz stereo 10ms bit-exact LPC2+Zstd encode+decode (us)";
        report.scenarios.push_back(sc);
        report.gates.push_back({
            "PERF-20", "48kHz stereo 10ms lossless audio encode+decode p99 <= 300 us",
            sc.passed, q.p99, 300.0, "us",
            "p50=" + std::to_string(q.p50) + "us bytes=" + std::to_string(encoded_bytes) +
                " (" + std::to_string(saved_pct) + "% saved)"
        });
    }

    if (jpeg_available()) {
        ReservationPool pool(32U * 1024U * 1024U);
        const unsigned w = 1920, h = 1080;
        std::string raw(static_cast<std::size_t>(w) * h * 3U, '\0');
        for (unsigned y = 0; y < h; ++y) {
            for (unsigned x = 0; x < w; ++x) {
                const std::size_t o = (static_cast<std::size_t>(y) * w + x) * 3U;
                raw[o] = static_cast<char>((x * 255U) / w);
                raw[o + 1U] = static_cast<char>((y * 255U) / h);
                raw[o + 2U] = static_cast<char>(((x ^ y) & 0x7FU) + 64U);
            }
        }
        SampleSeries enc_ms, dec_ms;
        enc_ms.reserve(15);
        dec_ms.reserve(15);
        std::string decoded(raw.size(), '\0');
        std::size_t enc_bytes = 0;
        for (int i = 0; i < 18; ++i) {
            const auto t0 = Clock::now();
            auto c = jpeg_compress_rgb24(raw, w, h, {}, 82, reference_profile.encoded, pool);
            const auto t1 = Clock::now();
            if (!c) throw std::runtime_error("1080p JPEG compress failed");
            enc_bytes = c->bytes.size();
            const bool ok = jpeg_decompress_rgb24(c->bytes, decoded, w, h, {}, reference_profile.encoded);
            const auto t2 = Clock::now();
            if (!ok) throw std::runtime_error("1080p JPEG decompress failed");
            if (i >= 3) {
                enc_ms.record(std::chrono::duration<double, std::milli>(t1 - t0).count());
                dec_ms.record(std::chrono::duration<double, std::milli>(t2 - t1).count());
            }
        }
        const auto eq = enc_ms.raw_summary();
        const auto dq = dec_ms.raw_summary();
        const double saved_pct = 100.0 * (1.0 - static_cast<double>(enc_bytes) / static_cast<double>(raw.size()));
        ScenarioResult sc;
        sc.name = "M6_video_jpeg_1080p";
        sc.profile = "micro";
        sc.passed = eq.p50 <= 12.0 && dq.p50 <= 10.0 && saved_pct >= 90.0;
        sc.raw_latency = eq;
        sc.co_latency = dq;
        sc.metrics["encoded_kib"] = static_cast<double>(enc_bytes) / 1024.0;
        sc.metrics["saved_pct"] = saved_pct;
        sc.detail = "1080p RGB24 SIMD JPEG q=82 encode(raw_latency) & decode(co_latency) (ms)";
        report.scenarios.push_back(sc);
        report.gates.push_back({
            "PERF-21", "1080p fast-motion SIMD JPEG encode <= 12ms & >= 90% saved",
            sc.passed, eq.p50, 12.0, "ms",
            "enc=" + std::to_string(eq.p50) + "ms dec=" + std::to_string(dq.p50) +
                "ms size=" + std::to_string(enc_bytes / 1024.0) + "KiB (" + std::to_string(saved_pct) + "% saved)"
        });

        // Measure 4-strip parallel region JPEG encode+decode for 1080p live video updates.
        const std::vector<JpegRect> vstrips{
            {w, 272, w * 3U}, {w, 272, w * 3U}, {w, 272, w * 3U}, {w, 264, w * 3U}
        };
        SampleSeries renc_ms, rdec_ms;
        renc_ms.reserve(15);
        rdec_ms.reserve(15);
        std::size_t renc_bytes = 0;
        for (int i = 0; i < 18; ++i) {
            const auto t0 = Clock::now();
            auto c = jpeg_compress_rgb24(raw, w, h, vstrips, 82, reference_profile.encoded, pool);
            const auto t1 = Clock::now();
            if (!c) throw std::runtime_error("1080p region JPEG compress failed");
            renc_bytes = c->bytes.size();
            const bool ok = jpeg_decompress_rgb24(c->bytes, decoded, w, h, vstrips, reference_profile.encoded);
            const auto t2 = Clock::now();
            if (!ok) throw std::runtime_error("1080p region JPEG decompress failed");
            if (i >= 3) {
                renc_ms.record(std::chrono::duration<double, std::milli>(t1 - t0).count());
                rdec_ms.record(std::chrono::duration<double, std::milli>(t2 - t1).count());
            }
        }
        const auto req = renc_ms.raw_summary();
        const auto rdq = rdec_ms.raw_summary();
        ScenarioResult rsc;
        rsc.name = "M6_video_region_jpeg_1080p";
        rsc.profile = "micro";
        rsc.passed = req.p50 <= 4.0 && rdq.p50 <= 4.0;
        rsc.raw_latency = req;
        rsc.co_latency = rdq;
        rsc.metrics["encoded_kib"] = static_cast<double>(renc_bytes) / 1024.0;
        rsc.detail = "1080p 4-strip parallel region JPEG q=82 enc(raw) & dec(co) (ms)";
        report.scenarios.push_back(rsc);
    }
}

}  // namespace

int main(int argc, char** argv) {
    try {
        std::string out_dir;
        std::string revision = "goyshell";
        for (int i = 1; i + 1 < argc; i += 2) {
            const std::string_view arg(argv[i]);
            if (arg == "--out-dir") out_dir = argv[i + 1];
            else if (arg == "--revision") revision = argv[i + 1];
        }
        BenchReport report;
        report.suite = "micro";
        report.revision = revision;
        report.environment = host_environment_summary();

        bench_wire_parse(report);
        bench_damage_planner(report);
        bench_codecs(report);
        bench_ledger_4k_credit(report);
        bench_xvfb_capture(report);
        bench_audio_and_video(report);

        std::cout << report.to_markdown() << '\n';
        if (!out_dir.empty()) {
            fs::create_directories(out_dir);
            (void)write_text_file(out_dir + "/summary.json", report.to_json());
            (void)write_text_file(out_dir + "/metrics.csv", report.to_csv());
            (void)write_text_file(out_dir + "/verdict.md", report.to_markdown());
            (void)write_text_file(out_dir + "/environment.txt", report.environment + "\n");
        }
        return report.all_passed() ? 0 : 1;
    } catch (const std::exception& err) {
        std::cerr << "micro_bench error: " << err.what() << '\n';
        return 1;
    }
}
