#include "xgshell/audio/audio_codec.hpp"
#include "xgshell/protocol/wire.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {

using namespace xgshell::audio;
using namespace xgshell::protocol;

void check(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

std::vector<std::int16_t> sine_stereo(std::uint16_t samples, double freq_l, double freq_r, std::uint32_t offset) {
    std::vector<std::int16_t> pcm(static_cast<std::size_t>(samples) * 2U);
    for (std::uint16_t i = 0; i < samples; ++i) {
        const double t = static_cast<double>(offset + i) / static_cast<double>(default_sample_rate);
        pcm[i * 2U] = static_cast<std::int16_t>(std::sin(2.0 * 3.1415926535 * freq_l * t) * 18000.0);
        pcm[i * 2U + 1U] = static_cast<std::int16_t>(std::sin(2.0 * 3.1415926535 * freq_r * t) * 14000.0);
    }
    return pcm;
}

void test_lossless_bit_exact() {
    AudioEncoder enc(default_sample_rate, 2, true, 0);
    AudioDecoder dec(default_sample_rate, 2);
    check(!enc.using_opus(), "lossless mode must not use Opus");

    std::size_t total_raw = 0;
    std::size_t total_enc = 0;
    for (std::uint32_t f = 0; f < 25; ++f) {
        const auto pcm = sine_stereo(default_frame_samples, 440.0 + f * 15.0, 660.0, f * default_frame_samples);
        EncodedAudio pkt;
        check(enc.encode(pcm.data(), default_frame_samples, pkt), "lossless encode");
        check(pkt.codec == CodecId::ZstdDeltaPcm || pkt.codec == CodecId::Pcm16, "valid lossless codec");
        std::vector<std::int16_t> out;
        check(dec.decode(pkt.codec, pkt.bytes, default_frame_samples, out), "lossless decode");
        check(out == pcm, "lossless PCM must be bit-exact");
        total_raw += pcm.size() * 2U;
        total_enc += pkt.bytes.size();
    }
    check(total_enc < total_raw, "lossless LPC2+Zstd should shrink tonal audio");
}

void test_opus_low_latency() {
    if (!opus_runtime_available()) return;
    AudioEncoder enc(default_sample_rate, 2, false, default_stereo_bitrate);
    AudioDecoder dec(default_sample_rate, 2);
    check(enc.using_opus(), "Opus encoder active");

    double energy = 0.0;
    for (std::uint32_t f = 0; f < 10; ++f) {
        const auto pcm = sine_stereo(default_frame_samples, 440.0, 554.37, f * default_frame_samples);
        EncodedAudio pkt;
        check(enc.encode(pcm.data(), default_frame_samples, pkt), "Opus encode");
        check(pkt.codec == CodecId::Opus && pkt.bytes.size() < 400, "compact 10ms Opus frame");
        std::vector<std::int16_t> out;
        check(dec.decode(CodecId::Opus, pkt.bytes, default_frame_samples, out), "Opus decode");
        check(out.size() == pcm.size(), "Opus sample count");
        if (f >= 4) {
            for (const auto s : out) energy += static_cast<double>(s) * s;
        }
    }
    check(energy > 1e8, "Opus decoded signal preserves energy");

    std::vector<std::int16_t> plc;
    check(dec.conceal_loss(default_frame_samples, plc) && plc.size() == default_frame_samples * 2U, "Opus PLC");

    // 20 ms high-fidelity 192 kbps Opus roundtrip via zero-allocation decode_into.
    AudioEncoder hi_enc(default_sample_rate, 2, false, hifi_stereo_bitrate);
    AudioDecoder hi_dec(default_sample_rate, 2);
    double hi_energy = 0.0;
    std::vector<std::int16_t> stack_out(static_cast<std::size_t>(hifi_frame_samples) * 2U);
    for (std::uint32_t f = 0; f < 6; ++f) {
        const auto pcm = sine_stereo(hifi_frame_samples, 440.0, 659.25, f * hifi_frame_samples);
        EncodedAudio pkt;
        check(hi_enc.encode(pcm.data(), hifi_frame_samples, pkt), "20 ms Opus encode");
        check(pkt.codec == CodecId::Opus && pkt.bytes.size() < 1200, "compact 20 ms Opus frame");
        check(hi_dec.decode_into(CodecId::Opus, pkt.bytes, hifi_frame_samples, stack_out.data(), stack_out.size()),
              "20 ms zero-alloc Opus decode_into");
        if (f >= 2) {
            for (const auto s : stack_out) hi_energy += static_cast<double>(s) * s;
        }
    }
    check(hi_energy > 1e8, "20 ms Opus signal preserves energy");

    // Quiet-floor (-72 dBFS) gate suppresses +/-3 LSB dither noise while passing real tones.
    std::vector<std::int16_t> dither(static_cast<std::size_t>(hifi_frame_samples) * 2U, 3);
    check(is_quiet_audio(dither.data(), dither.size(), quiet_floor_pcm), "dither below -72 dBFS is quiet");
    SilenceGate qgate(3, quiet_floor_pcm);
    bool idle_edge = false;
    check(!qgate.observe(dither.data(), dither.size(), idle_edge) && !idle_edge, "quiet gate ignores dither");
}

void test_silence_gate_and_jitter() {
    std::vector<std::int16_t> zeros(default_frame_samples * 2U, 0);
    auto tone = sine_stereo(default_frame_samples, 440.0, 440.0, 0);
    check(is_digital_silence(zeros.data(), zeros.size()), "all zeros detected as silence");
    check(!is_digital_silence(tone.data(), tone.size()), "tone is not silence");

    SilenceGate gate(5);
    bool entered_idle = false;
    check(!gate.observe(zeros.data(), zeros.size(), entered_idle) && !entered_idle, "starts idle");
    check(gate.observe(tone.data(), tone.size(), entered_idle) && !entered_idle, "wakes on first non-zero");
    for (int i = 0; i < 4; ++i) {
        check(gate.observe(zeros.data(), zeros.size(), entered_idle) && !entered_idle, "holdover preserves tails");
    }
    check(!gate.observe(zeros.data(), zeros.size(), entered_idle) && entered_idle, "enters idle after holdover");
    check(!gate.observe(zeros.data(), zeros.size(), entered_idle) && !entered_idle, "stays silent zero bytes");

    AudioJitterBuffer jb(2, default_frame_samples, 2, 8);
    std::vector<std::int16_t> out;
    check(!jb.pop(out), "underrun before priming");
    for (std::uint64_t i = 0; i < 12; ++i) {
        jb.push(sine_stereo(default_frame_samples, 440.0, 440.0, static_cast<std::uint32_t>(i * default_frame_samples)),
                1000000ULL + i * 10000ULL);
    }
    const auto st = jb.stats();
    check(st.queued_frames <= 8 && st.merged_drops > 0, "bounded jitter buffer drains bursts smoothly");
    check(jb.pop(out) && out.size() == default_frame_samples * 2U, "pop primed frame");
}

void test_mic_limiter_and_claps() {
    std::vector<std::int16_t> quiet{0, 1000, -12000, 24576, -24576};
    auto copy = quiet;
    soft_limit_pcm(copy.data(), copy.size());
    check(copy == quiet, "soft limiter keeps normal speech bit-exact");

    std::vector<std::int16_t> peaks{28000, 32767, -28000, -32767, -32768};
    soft_limit_pcm(peaks.data(), peaks.size());
    check(peaks[0] > 24576 && peaks[1] > peaks[0] && peaks[1] < 31500,
          "positive clap peaks compress smoothly without clipping");
    check(peaks[2] < -24576 && peaks[3] < peaks[2] && peaks[3] > -31500 && peaks[4] > -31500,
          "negative clap peaks compress smoothly without wrapping");

    if (!opus_runtime_available()) return;
    AudioEncoder enc(default_sample_rate, 1, false, default_mic_bitrate);
    AudioDecoder dec(default_sample_rate, 1);
    check(enc.using_opus(), "mono mic Opus VOIP encoder active");

    std::vector<std::int16_t> out(default_frame_samples, 0);
    int clap_peak = 0;
    for (std::uint32_t f = 0; f < 6; ++f) {
        std::vector<std::int16_t> pcm(default_frame_samples, 0);
        if (f == 1) {
            for (std::size_t i = 0; i < pcm.size(); ++i) {
                pcm[i] = (i % 2U == 0U) ? 32767 : -32767;
            }
        } else if (f >= 2) {
            for (std::size_t i = 0; i < pcm.size(); ++i) {
                const double t = static_cast<double>(f * default_frame_samples + i) /
                                 static_cast<double>(default_sample_rate);
                pcm[i] = static_cast<std::int16_t>(std::sin(2.0 * 3.1415926535 * 1200.0 * t) * 32000.0);
            }
        }
        soft_limit_pcm(pcm.data(), pcm.size());
        EncodedAudio pkt;
        check(enc.encode(pcm.data(), default_frame_samples, pkt), "mono mic encode");
        check(pkt.codec == CodecId::Opus && pkt.bytes.size() < 400, "compact mono mic frame");
        check(dec.decode_into(CodecId::Opus, pkt.bytes, default_frame_samples, out.data(), out.size()),
              "mono mic decode_into");
        if (f >= 1) {
            for (const auto s : out) {
                clap_peak = std::max(clap_peak, std::abs(static_cast<int>(s)));
            }
        }
    }
    check(clap_peak > 15000, "loud claps and screams preserve strong level through mic Opus");
}

void test_wire_audio_roundtrip() {
    ParsedAudioConfig cfg{1, 1, 48000, 2, 480, 160000};
    const auto cfg_bytes = payload_for(cfg);
    const auto parsed_cfg = parse_audio_config(cfg_bytes);
    check(parsed_cfg && parsed_cfg->bitrate == 160000 && parsed_cfg->channels == 2, "parse audio config");

    std::string body(120, 'A');
    ParsedAudioFrame fr{1, 1, 7, 3360, 480, body};
    const auto fr_bytes = payload_for(fr);
    const auto parsed_fr = parse_audio_frame(fr_bytes);
    check(parsed_fr && parsed_fr->sequence == 7 && parsed_fr->payload == body, "parse audio frame");
}

}  // namespace

int main() {
    try {
        test_lossless_bit_exact();
        test_opus_low_latency();
        test_silence_gate_and_jitter();
        test_mic_limiter_and_claps();
        test_wire_audio_roundtrip();
        std::cout << "Audio codec, silence gate, jitter buffer, and wire tests passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
