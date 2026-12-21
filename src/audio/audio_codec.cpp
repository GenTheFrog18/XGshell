#include "xgshell/audio/audio_codec.hpp"
#include "common/posix_utils.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <mutex>

#ifdef XGSHELL_HAVE_ZSTD
#include <zstd.h>
#endif

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#endif

namespace xgshell::audio {
namespace {

constexpr int opus_app_voip = 2048;
constexpr int opus_app_audio = 2049;
constexpr int opus_set_bitrate_req = 4002;
constexpr int opus_set_vbr_req = 4006;
constexpr int opus_set_bandwidth_req = 4008;
constexpr int opus_set_complexity_req = 4010;
constexpr int opus_set_inband_fec_req = 4012;
constexpr int opus_set_packet_loss_req = 4014;
constexpr int opus_set_dtx_req = 4016;
constexpr int opus_set_signal_req = 4024;
constexpr int opus_signal_voice = 3001;
constexpr int opus_signal_music = 3002;
constexpr int opus_bandwidth_fullband = 1105;

struct OpusEncoder;
struct OpusDecoder;

struct OpusApi {
    void* handle = nullptr;
    OpusEncoder* (*encoder_create)(std::int32_t fs, int channels, int application, int* error) = nullptr;
    void (*encoder_destroy)(OpusEncoder* st) = nullptr;
    int (*encoder_ctl)(OpusEncoder* st, int request, ...) = nullptr;
    std::int32_t (*encode)(OpusEncoder* st, const std::int16_t* pcm, int frame_size,
                           unsigned char* data, std::int32_t max_data_bytes) = nullptr;
    OpusDecoder* (*decoder_create)(std::int32_t fs, int channels, int* error) = nullptr;
    void (*decoder_destroy)(OpusDecoder* st) = nullptr;
    int (*decode)(OpusDecoder* st, const unsigned char* data, std::int32_t len,
                  std::int16_t* pcm, int frame_size, int decode_fec) = nullptr;
    bool loaded = false;
};

const OpusApi& opus_api() noexcept {
    static OpusApi api;
    static std::once_flag once;
    std::call_once(once, [] {
        // Pin exact SONAME to avoid unversioned library search surprises.
        api.handle = ::dlopen("libopus.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (!api.handle) return;
        const bool ok =
            common::resolve_symbol(api.handle, "opus_encoder_create", api.encoder_create) &&
            common::resolve_symbol(api.handle, "opus_encoder_destroy", api.encoder_destroy) &&
            common::resolve_symbol(api.handle, "opus_encoder_ctl", api.encoder_ctl) &&
            common::resolve_symbol(api.handle, "opus_encode", api.encode) &&
            common::resolve_symbol(api.handle, "opus_decoder_create", api.decoder_create) &&
            common::resolve_symbol(api.handle, "opus_decoder_destroy", api.decoder_destroy) &&
            common::resolve_symbol(api.handle, "opus_decode", api.decode);
        if (!ok) {
            ::dlclose(api.handle);
            api.handle = nullptr;
            return;
        }
        api.loaded = true;
    });
    return api;
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("avx2")))
bool is_silence_avx2(const std::int16_t* pcm, std::size_t count) noexcept {
    std::size_t i = 0;
    for (; i + 16 <= count; i += 16) {
        __m256i v;
        std::memcpy(&v, pcm + i, 32);
        if (!_mm256_testz_si256(v, v)) return false;
    }
    for (; i < count; ++i) {
        if (pcm[i] != 0) return false;
    }
    return true;
}

__attribute__((target("avx2")))
bool is_quiet_avx2(const std::int16_t* pcm, std::size_t count, std::int16_t threshold) noexcept {
    const __m256i lim = _mm256_set1_epi16(threshold);
    std::size_t i = 0;
    for (; i + 16 <= count; i += 16) {
        __m256i v;
        std::memcpy(&v, pcm + i, 32);
        const __m256i av = _mm256_abs_epi16(v);
        if (_mm256_movemask_epi8(_mm256_cmpgt_epi16(av, lim)) != 0) return false;
    }
    for (; i < count; ++i) {
        const int s = pcm[i];
        if (s > threshold || s < -threshold) return false;
    }
    return true;
}
#endif

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("avx2")))
void lpc3_channel_avx2(const std::uint16_t* src, unsigned n, unsigned char* hi, unsigned char* lo) noexcept {
    // 1st three samples handle warmup boundary cleanly.
    const unsigned head = std::min(n, 3U);
    for (unsigned s = 0; s < head; ++s) {
        const std::uint16_t pred = (s == 0) ? 0U : (s == 1) ? src[0]
            : static_cast<std::uint16_t>(static_cast<std::uint16_t>(2U * src[1]) - src[0]);
        const auto res = static_cast<std::uint16_t>(src[s] - pred);
        hi[s] = static_cast<unsigned char>(res >> 8);
        lo[s] = static_cast<unsigned char>(res & 0xFFU);
    }
    const __m256i low_mask = _mm256_set1_epi16(0x00FF);
    unsigned s = head;
    for (; s + 16U <= n; s += 16U) {
        __m256i c, p1, p2, p3;
        std::memcpy(&c, src + s, 32);
        std::memcpy(&p1, src + s - 1, 32);
        std::memcpy(&p2, src + s - 2, 32);
        std::memcpy(&p3, src + s - 3, 32);
        // res = c - (3*p1 - 3*p2 + p3) = (c - p3) - 3*(p1 - p2)
        const __m256i d12 = _mm256_sub_epi16(p1, p2);
        const __m256i three_d12 = _mm256_add_epi16(d12, _mm256_add_epi16(d12, d12));
        const __m256i res = _mm256_sub_epi16(_mm256_sub_epi16(c, p3), three_d12);
        const __m256i v_hi = _mm256_srli_epi16(res, 8);
        const __m256i v_lo = _mm256_and_si256(res, low_mask);
        const __m256i packed_hi = _mm256_permute4x64_epi64(_mm256_packus_epi16(v_hi, v_hi), 0xD8);
        const __m256i packed_lo = _mm256_permute4x64_epi64(_mm256_packus_epi16(v_lo, v_lo), 0xD8);
        const __m128i out_hi = _mm256_castsi256_si128(packed_hi);
        const __m128i out_lo = _mm256_castsi256_si128(packed_lo);
        std::memcpy(hi + s, &out_hi, 16);
        std::memcpy(lo + s, &out_lo, 16);
    }
    for (; s < n; ++s) {
        const std::uint16_t pred = static_cast<std::uint16_t>(
            static_cast<std::uint16_t>(3U * src[s - 1]) - static_cast<std::uint16_t>(3U * src[s - 2]) + src[s - 3]);
        const auto res = static_cast<std::uint16_t>(src[s] - pred);
        hi[s] = static_cast<unsigned char>(res >> 8);
        lo[s] = static_cast<unsigned char>(res & 0xFFU);
    }
}
#endif

// Adaptive Mid-Side stereo lifting + 3rd-order fixed LPC + byte-plane split (bit-exact).
void lpc2_encode_planes(const std::int16_t* pcm, std::uint16_t frame_samples, std::uint8_t channels,
                        std::vector<unsigned char>& planes) {
    const std::size_t total = static_cast<std::size_t>(frame_samples) * channels;
    planes.resize(1U + total * 2U);
    alignas(32) std::uint16_t ch0[960];
    alignas(32) std::uint16_t ch1[960];
    bool use_ms = false;
    if (channels == 2) {
        std::uint64_t sum_r = 0, sum_diff = 0;
        for (unsigned s = 0; s < frame_samples; ++s) {
            const int l = pcm[static_cast<std::size_t>(s) * 2U];
            const int r = pcm[static_cast<std::size_t>(s) * 2U + 1U];
            ch0[s] = static_cast<std::uint16_t>(l);
            ch1[s] = static_cast<std::uint16_t>(r);
            sum_r += static_cast<std::uint64_t>(r < 0 ? -r : r);
            const int d = l - r;
            sum_diff += static_cast<std::uint64_t>(d < 0 ? -d : d);
        }
        use_ms = sum_diff < sum_r;
        if (use_ms) {
            for (unsigned s = 0; s < frame_samples; ++s) {
                const auto l = ch0[s];
                const auto r = ch1[s];
                ch0[s] = r;
                ch1[s] = static_cast<std::uint16_t>(l - r);
            }
        }
    } else {
        for (unsigned s = 0; s < frame_samples; ++s) {
            ch0[s] = static_cast<std::uint16_t>(pcm[s]);
        }
    }
    planes[0] = static_cast<unsigned char>(use_ms ? 1 : 0);
    unsigned char* hi = planes.data() + 1U;
    unsigned char* lo = hi + total;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
    if (has_avx2) {
        lpc3_channel_avx2(ch0, frame_samples, hi, lo);
        if (channels == 2) lpc3_channel_avx2(ch1, frame_samples, hi + frame_samples, lo + frame_samples);
        return;
    }
#endif
    const std::uint16_t* bufs[2] = {ch0, ch1};
    for (unsigned ch = 0; ch < channels; ++ch) {
        const auto* src = bufs[ch];
        unsigned char* h_out = hi + static_cast<std::size_t>(ch) * frame_samples;
        unsigned char* l_out = lo + static_cast<std::size_t>(ch) * frame_samples;
        std::uint16_t p1 = 0, p2 = 0, p3 = 0;
        for (unsigned s = 0; s < frame_samples; ++s) {
            const std::uint16_t cur = src[s];
            const std::uint16_t pred = (s == 0) ? 0U
                : (s == 1) ? p1
                : (s == 2) ? static_cast<std::uint16_t>(static_cast<std::uint16_t>(2U * p1) - p2)
                : static_cast<std::uint16_t>(static_cast<std::uint16_t>(3U * p1) -
                                             static_cast<std::uint16_t>(3U * p2) + p3);
            const auto res = static_cast<std::uint16_t>(cur - pred);
            h_out[s] = static_cast<unsigned char>(res >> 8);
            l_out[s] = static_cast<unsigned char>(res & 0xFFU);
            p3 = p2;
            p2 = p1;
            p1 = cur;
        }
    }
}

bool lpc2_decode_planes(const unsigned char* planes, std::size_t len, std::uint16_t frame_samples,
                        std::uint8_t channels, std::int16_t* pcm) noexcept {
    const std::size_t total = static_cast<std::size_t>(frame_samples) * channels;
    if (!pcm || len != 1U + total * 2U || planes[0] > 1U) return false;
    const bool use_ms = planes[0] == 1U && channels == 2;
    const unsigned char* hi = planes + 1U;
    const unsigned char* lo = hi + total;
    const unsigned head = std::min<unsigned>(frame_samples, 3U);
    if (channels == 2) {
        // Fuse both stereo channels and Mid-Side undo into one sequential output pass.
        const unsigned char* h0 = hi;
        const unsigned char* l0 = lo;
        const unsigned char* h1 = hi + frame_samples;
        const unsigned char* l1 = lo + frame_samples;
        std::uint16_t a1 = 0, a2 = 0, a3 = 0;
        std::uint16_t b1 = 0, b2 = 0, b3 = 0;
        for (unsigned s = 0; s < head; ++s) {
            const auto r0 = static_cast<std::uint16_t>((static_cast<std::uint16_t>(h0[s]) << 8) | l0[s]);
            const auto r1 = static_cast<std::uint16_t>((static_cast<std::uint16_t>(h1[s]) << 8) | l1[s]);
            const std::uint16_t pa = (s == 0) ? 0U : (s == 1) ? a1
                : static_cast<std::uint16_t>(static_cast<std::uint16_t>(2U * a1) - a2);
            const std::uint16_t pb = (s == 0) ? 0U : (s == 1) ? b1
                : static_cast<std::uint16_t>(static_cast<std::uint16_t>(2U * b1) - b2);
            const auto c0 = static_cast<std::uint16_t>(pa + r0);
            const auto c1 = static_cast<std::uint16_t>(pb + r1);
            a3 = a2; a2 = a1; a1 = c0;
            b3 = b2; b2 = b1; b1 = c1;
            const std::size_t idx = static_cast<std::size_t>(s) * 2U;
            if (use_ms) {
                pcm[idx] = static_cast<std::int16_t>(static_cast<std::uint16_t>(c0 + c1));
                pcm[idx + 1U] = static_cast<std::int16_t>(c0);
            } else {
                pcm[idx] = static_cast<std::int16_t>(c0);
                pcm[idx + 1U] = static_cast<std::int16_t>(c1);
            }
        }
        if (use_ms) {
            for (unsigned s = head; s < frame_samples; ++s) {
                const auto r0 = static_cast<std::uint16_t>((static_cast<std::uint16_t>(h0[s]) << 8) | l0[s]);
                const auto r1 = static_cast<std::uint16_t>((static_cast<std::uint16_t>(h1[s]) << 8) | l1[s]);
                const auto pa = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(3U * a1) - static_cast<std::uint16_t>(3U * a2) + a3);
                const auto pb = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(3U * b1) - static_cast<std::uint16_t>(3U * b2) + b3);
                const auto c0 = static_cast<std::uint16_t>(pa + r0);
                const auto c1 = static_cast<std::uint16_t>(pb + r1);
                a3 = a2; a2 = a1; a1 = c0;
                b3 = b2; b2 = b1; b1 = c1;
                const std::size_t idx = static_cast<std::size_t>(s) * 2U;
                pcm[idx] = static_cast<std::int16_t>(static_cast<std::uint16_t>(c0 + c1));
                pcm[idx + 1U] = static_cast<std::int16_t>(c0);
            }
        } else {
            for (unsigned s = head; s < frame_samples; ++s) {
                const auto r0 = static_cast<std::uint16_t>((static_cast<std::uint16_t>(h0[s]) << 8) | l0[s]);
                const auto r1 = static_cast<std::uint16_t>((static_cast<std::uint16_t>(h1[s]) << 8) | l1[s]);
                const auto pa = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(3U * a1) - static_cast<std::uint16_t>(3U * a2) + a3);
                const auto pb = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(3U * b1) - static_cast<std::uint16_t>(3U * b2) + b3);
                const auto c0 = static_cast<std::uint16_t>(pa + r0);
                const auto c1 = static_cast<std::uint16_t>(pb + r1);
                a3 = a2; a2 = a1; a1 = c0;
                b3 = b2; b2 = b1; b1 = c1;
                const std::size_t idx = static_cast<std::size_t>(s) * 2U;
                pcm[idx] = static_cast<std::int16_t>(c0);
                pcm[idx + 1U] = static_cast<std::int16_t>(c1);
            }
        }
        return true;
    }
    std::uint16_t p1 = 0, p2 = 0, p3 = 0;
    for (unsigned s = 0; s < head; ++s) {
        const auto res = static_cast<std::uint16_t>((static_cast<std::uint16_t>(hi[s]) << 8) | lo[s]);
        const std::uint16_t pred = (s == 0) ? 0U : (s == 1) ? p1
            : static_cast<std::uint16_t>(static_cast<std::uint16_t>(2U * p1) - p2);
        const auto cur = static_cast<std::uint16_t>(pred + res);
        pcm[s] = static_cast<std::int16_t>(cur);
        p3 = p2; p2 = p1; p1 = cur;
    }
    for (unsigned s = head; s < frame_samples; ++s) {
        const auto res = static_cast<std::uint16_t>((static_cast<std::uint16_t>(hi[s]) << 8) | lo[s]);
        const auto pred = static_cast<std::uint16_t>(
            static_cast<std::uint16_t>(3U * p1) - static_cast<std::uint16_t>(3U * p2) + p3);
        const auto cur = static_cast<std::uint16_t>(pred + res);
        pcm[s] = static_cast<std::int16_t>(cur);
        p3 = p2; p2 = p1; p1 = cur;
    }
    return true;
}

void blend_merge_frames(std::vector<std::int16_t>& dst, const std::vector<std::int16_t>& next,
                        std::uint8_t channels) noexcept {
    if (dst.size() != next.size() || dst.empty() || !channels) return;
    const std::size_t samples = dst.size() / channels;
    // Smooth cosine crossfade over the second half avoids clicks during burst shedding.
    const std::size_t half = samples / 2U;
    for (std::size_t s = 0; s < samples; ++s) {
        const float w = (s < half) ? 0.0f
            : 0.5f * (1.0f - std::cos(3.14159265f * static_cast<float>(s - half) /
                                      static_cast<float>(std::max<std::size_t>(1, samples - half))));
        const float inv = 1.0f - w;
        for (unsigned c = 0; c < channels; ++c) {
            const std::size_t i = s * channels + c;
            const float mixed = static_cast<float>(dst[i]) * inv + static_cast<float>(next[i]) * w;
            dst[i] = static_cast<std::int16_t>(std::clamp(mixed, -32768.0f, 32767.0f));
        }
    }
}

}  // namespace

bool opus_runtime_available() noexcept {
    return opus_api().loaded;
}

bool is_digital_silence(const std::int16_t* pcm, std::size_t sample_count) noexcept {
    if (!pcm || sample_count == 0) return true;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
    if (has_avx2) return is_silence_avx2(pcm, sample_count);
#endif
    for (std::size_t i = 0; i < sample_count; ++i) {
        if (pcm[i] != 0) return false;
    }
    return true;
}

bool is_quiet_audio(const std::int16_t* pcm, std::size_t sample_count, std::int16_t threshold) noexcept {
    if (!pcm || sample_count == 0) return true;
    if (threshold <= 0) return is_digital_silence(pcm, sample_count);
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
    if (has_avx2) return is_quiet_avx2(pcm, sample_count, threshold);
#endif
    for (std::size_t i = 0; i < sample_count; ++i) {
        const int s = pcm[i];
        if (s > threshold || s < -threshold) return false;
    }
    return true;
}

void soft_limit_pcm(std::int16_t* pcm, std::size_t sample_count) noexcept {
    if (!pcm || sample_count == 0) return;
    constexpr float knee = 24576.0f;    // -2.5 dBFS: untouched below this level
    constexpr float headroom = 6224.0f; // Maps extreme peaks smoothly up to 30800 (-0.5 dBFS)
    for (std::size_t i = 0; i < sample_count; ++i) {
        const float x = static_cast<float>(pcm[i]);
        const float ax = std::abs(x);
        if (ax <= knee) continue;
        const float over = (ax - knee) / headroom;
        const float limited = knee + headroom * std::tanh(over);
        const float signed_out = x < 0.0f ? -limited : limited;
        pcm[i] = static_cast<std::int16_t>(std::clamp(signed_out, -32767.0f, 32767.0f));
    }
}

bool SilenceGate::observe(const std::int16_t* pcm, std::size_t sample_count, bool& entered_idle) noexcept {
    entered_idle = false;
    const bool quiet = floor_ > 0 ? is_quiet_audio(pcm, sample_count, floor_)
                                  : is_digital_silence(pcm, sample_count);
    if (!quiet) {
        silent_run_ = 0;
        idle_ = false;
        return true;
    }
    if (idle_) return false;
    if (++silent_run_ >= holdover_) {
        idle_ = true;
        entered_idle = true;
        return false;
    }
    return true;
}

struct AudioEncoder::State {
    std::uint32_t sample_rate = default_sample_rate;
    std::uint8_t channels = 2;
    bool lossless = false;
    OpusEncoder* opus = nullptr;
    std::vector<unsigned char> planes;
    std::vector<unsigned char> scratch;
#ifdef XGSHELL_HAVE_ZSTD
    ZSTD_CCtx* zstd = nullptr;
#endif

    ~State() {
        if (opus && opus_api().loaded) opus_api().encoder_destroy(opus);
#ifdef XGSHELL_HAVE_ZSTD
        if (zstd) ZSTD_freeCCtx(zstd);
#endif
    }
};

AudioEncoder::AudioEncoder(std::uint32_t sample_rate, std::uint8_t channels, bool lossless, std::uint32_t bitrate)
    : state_(std::make_unique<State>()) {
    state_->sample_rate = sample_rate;
    state_->channels = std::clamp<std::uint8_t>(channels, 1, 2);
    state_->lossless = lossless;
#ifdef XGSHELL_HAVE_ZSTD
    state_->zstd = ZSTD_createCCtx();
    if (state_->zstd) {
        ZSTD_CCtx_setParameter(state_->zstd, ZSTD_c_compressionLevel, 1);
        ZSTD_CCtx_setParameter(state_->zstd, ZSTD_c_contentSizeFlag, 0);
        ZSTD_CCtx_setParameter(state_->zstd, ZSTD_c_checksumFlag, 0);
        ZSTD_CCtx_setParameter(state_->zstd, ZSTD_c_dictIDFlag, 0);
    }
#endif
    if (!lossless && opus_api().loaded) {
        int err = 0;
        const int app = state_->channels == 1 ? opus_app_voip : opus_app_audio;
        state_->opus = opus_api().encoder_create(static_cast<std::int32_t>(sample_rate),
                                                 static_cast<int>(state_->channels), app, &err);
        if (state_->opus && err == 0) {
            const auto clamped_br = std::clamp<std::uint32_t>(bitrate, 16000, 510000);
            opus_api().encoder_ctl(state_->opus, opus_set_bitrate_req, static_cast<std::int32_t>(clamped_br));
            opus_api().encoder_ctl(state_->opus, opus_set_vbr_req, 1);
            opus_api().encoder_ctl(state_->opus, opus_set_bandwidth_req, opus_bandwidth_fullband);
            // SSH runs over reliable TCP, so skip in-band FEC overhead and put all bits into fidelity.
            opus_api().encoder_ctl(state_->opus, opus_set_complexity_req, state_->channels == 2 ? 6 : 5);
            opus_api().encoder_ctl(state_->opus, opus_set_inband_fec_req, 0);
            opus_api().encoder_ctl(state_->opus, opus_set_packet_loss_req, 0);
            opus_api().encoder_ctl(state_->opus, opus_set_dtx_req, 0);
            opus_api().encoder_ctl(state_->opus, opus_set_signal_req,
                                   state_->channels == 2 ? opus_signal_music : opus_signal_voice);
        } else if (state_->opus) {
            opus_api().encoder_destroy(state_->opus);
            state_->opus = nullptr;
        }
    }
}

AudioEncoder::~AudioEncoder() = default;

bool AudioEncoder::using_opus() const noexcept {
    return state_ && state_->opus != nullptr;
}

bool AudioEncoder::encode(const std::int16_t* pcm, std::uint16_t frame_samples, EncodedAudio& out) {
    if (!state_ || !pcm || frame_samples == 0 || frame_samples > 960) return false;
    const std::size_t raw_bytes = static_cast<std::size_t>(frame_samples) * state_->channels * sizeof(std::int16_t);
    if (!state_->lossless && state_->opus) {
        bool ok = false;
        out.bytes.resize_and_overwrite(4000, [&](char* dst, std::size_t cap) noexcept {
            const auto written = opus_api().encode(
                state_->opus, pcm, static_cast<int>(frame_samples),
                reinterpret_cast<unsigned char*>(dst), static_cast<std::int32_t>(cap));
            if (written > 0 && static_cast<std::size_t>(written) <= cap) {
                ok = true;
                return static_cast<std::size_t>(written);
            }
            return std::size_t{0};
        });
        if (ok) {
            out.codec = CodecId::Opus;
            return true;
        }
    }
#ifdef XGSHELL_HAVE_ZSTD
    if (state_->zstd) {
        lpc2_encode_planes(pcm, frame_samples, state_->channels, state_->planes);
        const std::size_t bound = ZSTD_compressBound(state_->planes.size());
        bool ok = false;
        out.bytes.resize_and_overwrite(bound, [&](char* dst, std::size_t cap) noexcept {
            const std::size_t compressed = ZSTD_compress2(
                state_->zstd, dst, cap, state_->planes.data(), state_->planes.size());
            if (!ZSTD_isError(compressed) && compressed > 0 && compressed + 8 < raw_bytes) {
                ok = true;
                return compressed;
            }
            return std::size_t{0};
        });
        if (ok) {
            out.codec = CodecId::ZstdDeltaPcm;
            return true;
        }
    }
#endif
    out.codec = CodecId::Pcm16;
    out.bytes.resize_and_overwrite(raw_bytes, [&](char* dst, std::size_t n) noexcept {
        std::memcpy(dst, pcm, n);
        return n;
    });
    return true;
}

struct AudioDecoder::State {
    std::uint32_t sample_rate = default_sample_rate;
    std::uint8_t channels = 2;
    OpusDecoder* opus = nullptr;
    std::vector<unsigned char> planes;
#ifdef XGSHELL_HAVE_ZSTD
    ZSTD_DCtx* zstd = nullptr;
#endif

    ~State() {
        if (opus && opus_api().loaded) opus_api().decoder_destroy(opus);
#ifdef XGSHELL_HAVE_ZSTD
        if (zstd) ZSTD_freeDCtx(zstd);
#endif
    }
};

AudioDecoder::AudioDecoder(std::uint32_t sample_rate, std::uint8_t channels)
    : state_(std::make_unique<State>()) {
    state_->sample_rate = sample_rate;
    state_->channels = std::clamp<std::uint8_t>(channels, 1, 2);
#ifdef XGSHELL_HAVE_ZSTD
    state_->zstd = ZSTD_createDCtx();
#endif
    if (opus_api().loaded) {
        int err = 0;
        state_->opus = opus_api().decoder_create(static_cast<std::int32_t>(sample_rate),
                                                 static_cast<int>(state_->channels), &err);
        if (state_->opus && err != 0) {
            opus_api().decoder_destroy(state_->opus);
            state_->opus = nullptr;
        }
    }
}

AudioDecoder::~AudioDecoder() = default;

bool AudioDecoder::decode_into(CodecId codec, std::string_view payload, std::uint16_t frame_samples,
                               std::int16_t* dst, std::size_t dst_samples) {
    if (!state_ || !dst || frame_samples == 0 || frame_samples > 960) return false;
    const std::size_t total_samples = static_cast<std::size_t>(frame_samples) * state_->channels;
    if (dst_samples < total_samples) return false;
    if (codec == CodecId::Silence) {
        std::memset(dst, 0, total_samples * sizeof(std::int16_t));
        return true;
    }
    if (codec == CodecId::Opus) {
        if (!state_->opus || payload.empty() || payload.size() > 8192) return false;
        const int decoded = opus_api().decode(
            state_->opus, reinterpret_cast<const unsigned char*>(payload.data()),
            static_cast<std::int32_t>(payload.size()), dst, static_cast<int>(frame_samples), 0);
        return decoded == static_cast<int>(frame_samples);
    }
    if (codec == CodecId::ZstdDeltaPcm) {
#ifdef XGSHELL_HAVE_ZSTD
        if (!state_->zstd || payload.empty()) return false;
        const std::size_t expected = 1U + total_samples * 2U;
        state_->planes.resize(expected);
        const std::size_t n = ZSTD_decompressDCtx(
            state_->zstd, state_->planes.data(), expected, payload.data(), payload.size());
        if (ZSTD_isError(n) || n != expected) return false;
        return lpc2_decode_planes(state_->planes.data(), n, frame_samples, state_->channels, dst);
#else
        return false;
#endif
    }
    if (codec == CodecId::Pcm16) {
        const std::size_t expected = total_samples * sizeof(std::int16_t);
        if (payload.size() != expected) return false;
        std::memcpy(dst, payload.data(), expected);
        return true;
    }
    return false;
}

bool AudioDecoder::decode(CodecId codec, std::string_view payload, std::uint16_t frame_samples,
                          std::vector<std::int16_t>& pcm) {
    if (!state_ || frame_samples == 0 || frame_samples > 960) return false;
    const std::size_t total_samples = static_cast<std::size_t>(frame_samples) * state_->channels;
    pcm.resize(total_samples);
    return decode_into(codec, payload, frame_samples, pcm.data(), total_samples);
}

bool AudioDecoder::conceal_loss_into(std::uint16_t frame_samples, std::int16_t* dst, std::size_t dst_samples) {
    if (!state_ || !dst || frame_samples == 0 || frame_samples > 960) return false;
    const std::size_t total_samples = static_cast<std::size_t>(frame_samples) * state_->channels;
    if (dst_samples < total_samples) return false;
    if (state_->opus) {
        const int decoded = opus_api().decode(state_->opus, nullptr, 0, dst, static_cast<int>(frame_samples), 0);
        if (decoded == static_cast<int>(frame_samples)) return true;
    }
    std::memset(dst, 0, total_samples * sizeof(std::int16_t));
    return true;
}

bool AudioDecoder::conceal_loss(std::uint16_t frame_samples, std::vector<std::int16_t>& pcm) {
    if (!state_ || frame_samples == 0 || frame_samples > 960) return false;
    const std::size_t total_samples = static_cast<std::size_t>(frame_samples) * state_->channels;
    pcm.resize(total_samples);
    return conceal_loss_into(frame_samples, pcm.data(), total_samples);
}

AudioJitterBuffer::AudioJitterBuffer(std::uint8_t channels, std::uint16_t frame_samples,
                                     std::size_t min_frames, std::size_t max_frames)
    : channels_(std::clamp<std::uint8_t>(channels, 1, 2)),
      frame_samples_(frame_samples ? frame_samples : default_frame_samples),
      min_frames_(std::max<std::size_t>(1, min_frames)),
      max_frames_(std::max<std::size_t>(min_frames_ + 2, max_frames)),
      target_frames_(min_frames_) {}

void AudioJitterBuffer::push(std::vector<std::int16_t> frame, std::uint64_t arrival_us) {
    const std::size_t expected = static_cast<std::size_t>(frame_samples_) * channels_;
    if (frame.size() != expected) return;
    ++pushed_;
    if (last_arrival_us_ != 0 && arrival_us >= last_arrival_us_) {
        const double delta = static_cast<double>(arrival_us - last_arrival_us_);
        const double nominal = static_cast<double>(frame_samples_) * 1000000.0 / default_sample_rate;
        const double dev = std::abs(delta - nominal);
        if (dev < 250000.0) {
            jitter_us_ = jitter_us_ * 0.9375 + dev * 0.0625;
            const auto desired = static_cast<std::size_t>(std::ceil((jitter_us_ * 2.0) / nominal));
            target_frames_ = std::clamp(desired, min_frames_, std::min<std::size_t>(8, max_frames_ - 2));
        }
    }
    last_arrival_us_ = arrival_us;
    queue_.push_back(std::move(frame));
    if (queue_.size() >= target_frames_) primed_ = true;

    // Drain TCP catch-up bursts smoothly with crossfade instead of hard drops.
    while (queue_.size() > std::min(max_frames_, target_frames_ + 4U) && queue_.size() >= 2U) {
        auto older = std::move(queue_.front());
        queue_.pop_front();
        blend_merge_frames(older, queue_.front(), channels_);
        queue_.front() = std::move(older);
        ++merged_drops_;
    }
}

bool AudioJitterBuffer::pop(std::vector<std::int16_t>& out) {
    const std::size_t expected = static_cast<std::size_t>(frame_samples_) * channels_;
    if (!primed_ || queue_.empty()) {
        primed_ = false;
        ++underruns_;
        out.assign(expected, 0);
        if (has_last_frame_ && last_frame_.size() == expected) {
            // Smooth 5 ms tail fade prevents hard clicks on underrun.
            const std::size_t fade = std::min<std::size_t>(frame_samples_ / 2U, frame_samples_);
            for (std::size_t s = 0; s < fade; ++s) {
                const float g = 1.0f - static_cast<float>(s) / static_cast<float>(fade);
                for (unsigned c = 0; c < channels_; ++c) {
                    const std::size_t idx = s * channels_ + c;
                    out[idx] = static_cast<std::int16_t>(static_cast<float>(last_frame_[idx]) * g);
                }
            }
            has_last_frame_ = false;
        }
        return false;
    }
    out = std::move(queue_.front());
    queue_.pop_front();
    if (last_frame_.size() != expected) last_frame_.resize(expected);
    std::memcpy(last_frame_.data(), out.data(), expected * sizeof(std::int16_t));
    has_last_frame_ = true;
    ++popped_;
    return true;
}

void AudioJitterBuffer::clear() {
    queue_.clear();
    has_last_frame_ = false;
    primed_ = false;
    last_arrival_us_ = 0;
}

JitterStats AudioJitterBuffer::stats() const noexcept {
    return {queue_.size(), target_frames_, pushed_, popped_, underruns_, merged_drops_, jitter_us_ / 1000.0};
}

}  // namespace xgshell::audio
