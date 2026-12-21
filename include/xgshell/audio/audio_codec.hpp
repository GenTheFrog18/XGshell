#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace xgshell::audio {

constexpr std::uint32_t default_sample_rate = 48000;
constexpr std::uint16_t default_frame_samples = 480; // 10 ms at 48 kHz (low-latency / mic mode)
constexpr std::uint16_t hifi_frame_samples = 960;    // 20 ms at 48 kHz (high-fidelity playback mode)
constexpr std::uint32_t default_stereo_bitrate = 160000;
constexpr std::uint32_t hifi_stereo_bitrate = 192000;
constexpr std::uint32_t default_mic_bitrate = 96000;
constexpr std::int16_t quiet_floor_pcm = 8;          // -72 dBFS gate catches digital dither noise
constexpr std::int16_t mic_quiet_floor_pcm = 4;      // -78 dBFS mic gate preserves soft speech and clap attacks

enum class CodecId : std::uint8_t {
    Opus = 1,
    ZstdDeltaPcm = 2,
    Pcm16 = 3,
    Silence = 4,
};

struct EncodedAudio {
    CodecId codec = CodecId::Pcm16;
    std::string bytes;
};

[[nodiscard]] bool opus_runtime_available() noexcept;
[[nodiscard]] bool is_digital_silence(const std::int16_t* pcm, std::size_t sample_count) noexcept;
[[nodiscard]] bool is_quiet_audio(const std::int16_t* pcm, std::size_t sample_count,
                                  std::int16_t threshold = quiet_floor_pcm) noexcept;
// Smooth soft-knee peak limiter leaves normal speech untouched and tames sudden claps/screams cleanly.
void soft_limit_pcm(std::int16_t* pcm, std::size_t sample_count) noexcept;

// Keeps reverb and music tails intact for 500 ms before pausing wire traffic on quiet audio.
class SilenceGate {
public:
    explicit SilenceGate(unsigned holdover_frames = 50, std::int16_t floor_threshold = 0) noexcept
        : holdover_(holdover_frames), silent_run_(holdover_frames), floor_(floor_threshold) {}

    // Returns true when the frame should be sent and marks idle transitions.
    [[nodiscard]] bool observe(const std::int16_t* pcm, std::size_t sample_count, bool& entered_idle) noexcept;
    void set_holdover(unsigned holdover_frames) noexcept {
        holdover_ = holdover_frames;
        if (idle_) silent_run_ = holdover_;
    }
    void reset() noexcept { silent_run_ = holdover_; idle_ = true; }
    [[nodiscard]] bool idle() const noexcept { return idle_; }

private:
    unsigned holdover_ = 50;
    unsigned silent_run_ = 50;
    std::int16_t floor_ = 0;
    bool idle_ = true;
};

class AudioEncoder {
public:
    AudioEncoder(std::uint32_t sample_rate, std::uint8_t channels, bool lossless, std::uint32_t bitrate);
    ~AudioEncoder();
    AudioEncoder(const AudioEncoder&) = delete;
    AudioEncoder& operator=(const AudioEncoder&) = delete;

    [[nodiscard]] bool using_opus() const noexcept;
    [[nodiscard]] bool encode(const std::int16_t* pcm, std::uint16_t frame_samples, EncodedAudio& out);

private:
    struct State;
    std::unique_ptr<State> state_;
};

class AudioDecoder {
public:
    AudioDecoder(std::uint32_t sample_rate, std::uint8_t channels);
    ~AudioDecoder();
    AudioDecoder(const AudioDecoder&) = delete;
    AudioDecoder& operator=(const AudioDecoder&) = delete;

    [[nodiscard]] bool decode(CodecId codec, std::string_view payload, std::uint16_t frame_samples,
                              std::vector<std::int16_t>& pcm);
    [[nodiscard]] bool decode_into(CodecId codec, std::string_view payload, std::uint16_t frame_samples,
                                   std::int16_t* dst, std::size_t dst_samples);
    [[nodiscard]] bool conceal_loss(std::uint16_t frame_samples, std::vector<std::int16_t>& pcm);
    [[nodiscard]] bool conceal_loss_into(std::uint16_t frame_samples, std::int16_t* dst, std::size_t dst_samples);

private:
    struct State;
    std::unique_ptr<State> state_;
};

struct JitterStats {
    std::size_t queued_frames = 0;
    std::size_t target_frames = 2;
    std::uint64_t pushed = 0;
    std::uint64_t popped = 0;
    std::uint64_t underruns = 0;
    std::uint64_t merged_drops = 0;
    double jitter_ms = 0.0;
};

// Bounded adaptive jitter buffer with click-free overlap-add burst draining.
class AudioJitterBuffer {
public:
    AudioJitterBuffer(std::uint8_t channels, std::uint16_t frame_samples,
                      std::size_t min_frames = 2, std::size_t max_frames = 16);

    void push(std::vector<std::int16_t> frame, std::uint64_t arrival_us);
    // Pops the next 10 ms frame and fades gently to zero on underrun.
    [[nodiscard]] bool pop(std::vector<std::int16_t>& out);
    void clear();
    [[nodiscard]] JitterStats stats() const noexcept;

private:
    std::uint8_t channels_;
    std::uint16_t frame_samples_;
    std::size_t min_frames_;
    std::size_t max_frames_;
    std::size_t target_frames_;
    bool primed_ = false;
    std::uint64_t last_arrival_us_ = 0;
    double jitter_us_ = 0.0;
    std::uint64_t pushed_ = 0;
    std::uint64_t popped_ = 0;
    std::uint64_t underruns_ = 0;
    std::uint64_t merged_drops_ = 0;
    std::deque<std::vector<std::int16_t>> queue_;
    std::vector<std::int16_t> last_frame_;
    bool has_last_frame_ = false;
};

}  // namespace xgshell::audio
