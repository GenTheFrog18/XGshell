#pragma once

#include "xgshell/audio/audio_codec.hpp"
#include "xgshell/protocol/wire.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace xgshell::audio {

struct OutgoingAudioFrame {
    std::uint8_t stream = 1; // 1=playback, 2=mic
    CodecId codec = CodecId::Opus;
    std::uint32_t sequence = 0;
    std::uint32_t timestamp = 0;
    std::uint16_t samples = default_frame_samples;
    std::string payload;
};

[[nodiscard]] bool pulse_runtime_available() noexcept;

class LocalAudioEngine {
public:
    LocalAudioEngine(bool enable_playback, bool enable_mic, bool lossless,
                     std::function<void()> wake_io);
    ~LocalAudioEngine();
    LocalAudioEngine(const LocalAudioEngine&) = delete;
    LocalAudioEngine& operator=(const LocalAudioEngine&) = delete;

    void set_playback_muted(bool muted) noexcept;
    void set_mic_muted(bool muted) noexcept;
    void configure_playback(const protocol::ParsedAudioConfig& cfg);
    void receive_playback(const protocol::ParsedAudioFrame& frame);
    [[nodiscard]] bool pop_mic_frame(OutgoingAudioFrame& out);
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class RemoteAudioEngine {
public:
    RemoteAudioEngine(const std::string& runtime_dir, bool enable_playback, bool enable_mic,
                      bool lossless, std::function<void()> wake_io);
    ~RemoteAudioEngine();
    RemoteAudioEngine(const RemoteAudioEngine&) = delete;
    RemoteAudioEngine& operator=(const RemoteAudioEngine&) = delete;

    // Starts private virtual PulseAudio/PipeWire sink (and optional mic source).
    [[nodiscard]] bool start();
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> app_env() const;
    [[nodiscard]] bool active_playback() const noexcept;
    [[nodiscard]] bool active_mic() const noexcept;
    void configure(const protocol::ParsedAudioConfig& cfg);
    void receive_mic(const protocol::ParsedAudioFrame& frame);
    [[nodiscard]] bool pop_playback_frame(OutgoingAudioFrame& out);
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace xgshell::audio
