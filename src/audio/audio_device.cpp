#include "xgshell/audio/audio_device.hpp"

#include "s01/child_process.hpp"
#include "s01/unique_fd.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace xgshell::audio {
namespace {

using Clock = std::chrono::steady_clock;

constexpr int pa_stream_playback = 1;
constexpr int pa_stream_record = 2;
constexpr int pa_sample_s16le = 3;

struct PaSampleSpec {
    int format;
    std::uint32_t rate;
    std::uint8_t channels;
};

struct PaBufferAttr {
    std::uint32_t maxlength;
    std::uint32_t tlength;
    std::uint32_t prebuf;
    std::uint32_t minreq;
    std::uint32_t fragsize;
};

struct PaSimple;

struct PulseApi {
    void* handle = nullptr;
    PaSimple* (*simple_new)(const char* server, const char* name, int dir, const char* dev,
                            const char* stream_name, const PaSampleSpec* ss, const void* map,
                            const PaBufferAttr* attr, int* error) = nullptr;
    void (*simple_free)(PaSimple* s) = nullptr;
    int (*simple_read)(PaSimple* s, void* data, std::size_t bytes, int* error) = nullptr;
    int (*simple_write)(PaSimple* s, const void* data, std::size_t bytes, int* error) = nullptr;
    int (*simple_flush)(PaSimple* s, int* error) = nullptr;
    bool loaded = false;
};

template <typename Fn>
bool resolve_sym(void* handle, const char* name, Fn& out) noexcept {
    void* sym = ::dlsym(handle, name);
    if (!sym) return false;
    std::memcpy(&out, &sym, sizeof(out));
    return true;
}

const PulseApi& pulse_api() noexcept {
    static PulseApi api;
    static std::once_flag once;
    std::call_once(once, [] {
        api.handle = ::dlopen("libpulse-simple.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (!api.handle) return;
        const bool ok =
            resolve_sym(api.handle, "pa_simple_new", api.simple_new) &&
            resolve_sym(api.handle, "pa_simple_free", api.simple_free) &&
            resolve_sym(api.handle, "pa_simple_read", api.simple_read) &&
            resolve_sym(api.handle, "pa_simple_write", api.simple_write) &&
            resolve_sym(api.handle, "pa_simple_flush", api.simple_flush);
        if (!ok) {
            ::dlclose(api.handle);
            api.handle = nullptr;
            return;
        }
        api.loaded = true;
    });
    return api;
}

std::uint64_t now_us() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

std::string random_hex_tag() {
    std::array<unsigned char, 8> raw{};
    if (::getrandom(raw.data(), raw.size(), 0) != static_cast<ssize_t>(raw.size())) {
        const auto t = now_us();
        std::memcpy(raw.data(), &t, sizeof(t));
    }
    constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(16);
    for (unsigned char b : raw) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 15]);
    }
    return out;
}

// Runs pactl with literal argv (no shell) and returns trimmed stdout on exit 0.
std::optional<std::string> run_pactl(const std::vector<std::string>& args, int timeout_ms = 2000) {
    int pipefd[2]{-1, -1};
    if (::pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) != 0) return std::nullopt;
    s01::UniqueFd rd(pipefd[0]);
    s01::UniqueFd wr(pipefd[1]);

    s01::OwnedProcess proc;
    proc.kind = s01::ProcessKind::LocalWorker;
    proc.label = "pactl";
    std::vector<std::string> argv{"/usr/bin/pactl"};
    argv.insert(argv.end(), args.begin(), args.end());
    const s01::ChildStreams streams{-1, wr.get(), -1, false};
    if (!s01::spawn_child(proc, argv, {}, -1, -1, nullptr, &streams)) return std::nullopt;
    wr.reset();

    std::string out;
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (Clock::now() < deadline) {
        char buf[256];
        const auto n = ::read(rd.get(), buf, sizeof(buf));
        if (n > 0) {
            if (out.size() < 256) out.append(buf, static_cast<std::size_t>(n));
            continue;
        }
        if (n == 0) break;
        if (errno != EAGAIN && errno != EINTR) break;
        pollfd pfd{rd.get(), POLLIN, 0};
        ::poll(&pfd, 1, 20);
    }

    std::optional<int> status;
    while (Clock::now() < deadline) {
        if (!s01::child_exit(proc, status, nullptr)) break;
        if (status) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!status) {
        s01::stop_child(proc, 100, 200);
        return std::nullopt;
    }
    if (!WIFEXITED(*status) || WEXITSTATUS(*status) != 0) return std::nullopt;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
    return out;
}

bool digits_only(std::string_view s) noexcept {
    if (s.empty() || s.size() > 10) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

}  // namespace

bool pulse_runtime_available() noexcept {
    return pulse_api().loaded;
}

struct LocalAudioEngine::Impl {
    bool enable_playback = true;
    bool enable_mic = false;
    bool lossless = false;
    std::function<void()> wake_io;
    std::atomic<bool> stop_flag{false};
    std::atomic<bool> playback_muted{false};
    std::atomic<bool> mic_muted{false};

    std::mutex pb_mutex;
    std::condition_variable pb_cv;
    AudioDecoder pb_decoder{default_sample_rate, 2};
    AudioJitterBuffer pb_jitter{2, default_frame_samples};
    std::uint32_t pb_last_seq = 0;
    bool pb_have_seq = false;
    bool pb_idle = true;

    std::mutex mic_mutex;
    std::deque<OutgoingAudioFrame> mic_out;

    std::thread pb_thread;
    std::thread mic_thread;

    void playback_loop() {
        const auto& api = pulse_api();
        if (!api.loaded) return;
        PaSimple* stream = nullptr;
        const std::uint32_t frame_bytes = default_frame_samples * 2U * sizeof(std::int16_t);
        const PaSampleSpec spec{pa_sample_s16le, default_sample_rate, 2};
        const PaBufferAttr attr{
            frame_bytes * 8U,
            frame_bytes * 3U,
            frame_bytes * 2U,
            frame_bytes,
            0xFFFFFFFFU,
        };
        std::vector<std::int16_t> pcm;
        while (!stop_flag.load(std::memory_order_acquire)) {
            bool have_audio = false;
            {
                std::unique_lock<std::mutex> lock(pb_mutex);
                pb_cv.wait_for(lock, std::chrono::milliseconds(50), [&] {
                    return stop_flag.load(std::memory_order_acquire) || !pb_idle || pb_jitter.stats().queued_frames > 0;
                });
                if (stop_flag.load(std::memory_order_acquire)) break;
                if (pb_jitter.stats().queued_frames == 0 && pb_idle) {
                    if (stream) {
                        int err = 0;
                        api.simple_flush(stream, &err);
                        api.simple_free(stream);
                        stream = nullptr;
                    }
                    continue;
                }
                have_audio = pb_jitter.pop(pcm);
                if (!have_audio && !pb_idle) {
                    (void)pb_decoder.conceal_loss(default_frame_samples, pcm);
                }
            }
            if (pcm.empty()) continue;
            if (playback_muted.load(std::memory_order_acquire)) {
                std::fill(pcm.begin(), pcm.end(), std::int16_t{0});
            }
            if (!stream) {
                int err = 0;
                stream = api.simple_new(nullptr, "xgshell", pa_stream_playback, nullptr,
                                        "XGshell App Audio", &spec, nullptr, &attr, &err);
                if (!stream) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    continue;
                }
            }
            int err = 0;
            if (api.simple_write(stream, pcm.data(), pcm.size() * sizeof(std::int16_t), &err) < 0) {
                api.simple_free(stream);
                stream = nullptr;
            }
        }
        if (stream) api.simple_free(stream);
    }

    void mic_loop() {
        const auto& api = pulse_api();
        if (!api.loaded) return;
        const std::uint32_t frame_bytes = default_frame_samples * 1U * sizeof(std::int16_t);
        const PaSampleSpec spec{pa_sample_s16le, default_sample_rate, 1};
        const PaBufferAttr attr{
            frame_bytes * 6U,
            0xFFFFFFFFU,
            0xFFFFFFFFU,
            0xFFFFFFFFU,
            frame_bytes,
        };
        int err = 0;
        PaSimple* stream = api.simple_new(nullptr, "xgshell", pa_stream_record, nullptr,
                                          "XGshell Microphone", &spec, nullptr, &attr, &err);
        if (!stream) return;

        AudioEncoder encoder(default_sample_rate, 1, lossless, default_mic_bitrate);
        SilenceGate gate(50);
        std::vector<std::int16_t> pcm(default_frame_samples);
        std::uint32_t seq = 0;
        std::uint32_t ts = 0;
        while (!stop_flag.load(std::memory_order_acquire)) {
            if (api.simple_read(stream, pcm.data(), frame_bytes, &err) < 0) break;
            if (mic_muted.load(std::memory_order_acquire)) {
                std::fill(pcm.begin(), pcm.end(), std::int16_t{0});
            }
            bool entered_idle = false;
            const bool send = gate.observe(pcm.data(), pcm.size(), entered_idle);
            ts += default_frame_samples;
            if (!send && !entered_idle) continue;

            OutgoingAudioFrame out;
            out.stream = 2;
            out.sequence = ++seq;
            out.timestamp = ts;
            out.samples = default_frame_samples;
            if (entered_idle) {
                out.codec = CodecId::Silence;
            } else {
                EncodedAudio enc;
                if (!encoder.encode(pcm.data(), default_frame_samples, enc)) continue;
                out.codec = enc.codec;
                out.payload = std::move(enc.bytes);
            }
            {
                std::lock_guard<std::mutex> lock(mic_mutex);
                if (mic_out.size() >= 16) mic_out.pop_front();
                mic_out.push_back(std::move(out));
            }
            if (wake_io) wake_io();
        }
        api.simple_free(stream);
    }
};

LocalAudioEngine::LocalAudioEngine(bool enable_playback, bool enable_mic, bool lossless,
                                   std::function<void()> wake_io)
    : impl_(std::make_unique<Impl>()) {
    impl_->enable_playback = enable_playback;
    impl_->enable_mic = enable_mic;
    impl_->lossless = lossless;
    impl_->wake_io = std::move(wake_io);
    if (enable_playback && pulse_runtime_available()) {
        impl_->pb_thread = std::thread([this] { impl_->playback_loop(); });
    }
    if (enable_mic && pulse_runtime_available()) {
        impl_->mic_thread = std::thread([this] { impl_->mic_loop(); });
    }
}

LocalAudioEngine::~LocalAudioEngine() { stop(); }

void LocalAudioEngine::set_playback_muted(bool muted) noexcept {
    if (impl_) impl_->playback_muted.store(muted, std::memory_order_release);
}

void LocalAudioEngine::set_mic_muted(bool muted) noexcept {
    if (impl_) impl_->mic_muted.store(muted, std::memory_order_release);
}

void LocalAudioEngine::configure_playback(const protocol::ParsedAudioConfig& cfg) {
    if (!impl_ || cfg.stream != 1) return;
    std::lock_guard<std::mutex> lock(impl_->pb_mutex);
    impl_->pb_jitter.clear();
    impl_->pb_have_seq = false;
    impl_->pb_idle = true;
}

void LocalAudioEngine::receive_playback(const protocol::ParsedAudioFrame& frame) {
    if (!impl_ || !impl_->enable_playback || frame.stream != 1) return;
    const auto codec = static_cast<CodecId>(frame.codec);
    const auto arrival = now_us();
    std::lock_guard<std::mutex> lock(impl_->pb_mutex);
    if (codec == CodecId::Silence) {
        impl_->pb_idle = true;
        impl_->pb_cv.notify_one();
        return;
    }
    if (impl_->pb_have_seq && frame.sequence > impl_->pb_last_seq + 1U &&
        frame.sequence - impl_->pb_last_seq <= 4U) {
        for (std::uint32_t gap = impl_->pb_last_seq + 1U; gap < frame.sequence; ++gap) {
            std::vector<std::int16_t> concealed;
            if (impl_->pb_decoder.conceal_loss(frame.samples, concealed)) {
                impl_->pb_jitter.push(std::move(concealed), arrival);
            }
        }
    }
    std::vector<std::int16_t> pcm;
    if (!impl_->pb_decoder.decode(codec, frame.payload, frame.samples, pcm)) return;
    impl_->pb_last_seq = frame.sequence;
    impl_->pb_have_seq = true;
    impl_->pb_idle = false;
    impl_->pb_jitter.push(std::move(pcm), arrival);
    impl_->pb_cv.notify_one();
}

bool LocalAudioEngine::pop_mic_frame(OutgoingAudioFrame& out) {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lock(impl_->mic_mutex);
    if (impl_->mic_out.empty()) return false;
    out = std::move(impl_->mic_out.front());
    impl_->mic_out.pop_front();
    return true;
}

void LocalAudioEngine::stop() {
    if (!impl_) return;
    impl_->stop_flag.store(true, std::memory_order_release);
    impl_->pb_cv.notify_all();
    if (impl_->pb_thread.joinable()) impl_->pb_thread.join();
    if (impl_->mic_thread.joinable()) impl_->mic_thread.join();
}

struct RemoteAudioEngine::Impl {
    std::string runtime_dir;
    bool want_playback = false;
    bool want_mic = false;
    std::atomic<bool> lossless{false};
    std::function<void()> wake_io;
    std::atomic<bool> stop_flag{false};

    std::string sink_name;
    std::string sink_module_id;
    std::string source_name;
    std::string source_module_id;
    std::string mic_fifo_path;
    s01::UniqueFd mic_fifo_fd;

    std::mutex out_mutex;
    std::deque<OutgoingAudioFrame> playback_out;

    std::mutex mic_mutex;
    AudioDecoder mic_decoder{default_sample_rate, 1};

    std::thread capture_thread;

    void capture_loop() {
        const auto& api = pulse_api();
        if (!api.loaded || sink_name.empty()) return;
        const std::string monitor = sink_name + ".monitor";
        const std::uint32_t frame_bytes = default_frame_samples * 2U * sizeof(std::int16_t);
        const PaSampleSpec spec{pa_sample_s16le, default_sample_rate, 2};
        const PaBufferAttr attr{
            frame_bytes * 6U,
            0xFFFFFFFFU,
            0xFFFFFFFFU,
            0xFFFFFFFFU,
            frame_bytes,
        };
        int err = 0;
        PaSimple* stream = api.simple_new(nullptr, "xgshell-server", pa_stream_record, monitor.c_str(),
                                          "XGshell App Capture", &spec, nullptr, &attr, &err);
        if (!stream) return;

        bool cur_lossless = lossless.load(std::memory_order_acquire);
        auto encoder = std::make_unique<AudioEncoder>(default_sample_rate, 2, cur_lossless, default_stereo_bitrate);
        SilenceGate gate(50);
        std::vector<std::int16_t> pcm(static_cast<std::size_t>(default_frame_samples) * 2U);
        std::uint32_t seq = 0;
        std::uint32_t ts = 0;

        while (!stop_flag.load(std::memory_order_acquire)) {
            if (api.simple_read(stream, pcm.data(), frame_bytes, &err) < 0) break;
            const bool want_ll = lossless.load(std::memory_order_acquire);
            if (want_ll != cur_lossless) {
                cur_lossless = want_ll;
                encoder = std::make_unique<AudioEncoder>(default_sample_rate, 2, cur_lossless, default_stereo_bitrate);
            }
            bool entered_idle = false;
            const bool send = gate.observe(pcm.data(), pcm.size(), entered_idle);
            ts += default_frame_samples;
            if (!send && !entered_idle) continue;

            OutgoingAudioFrame out;
            out.stream = 1;
            out.sequence = ++seq;
            out.timestamp = ts;
            out.samples = default_frame_samples;
            if (entered_idle) {
                out.codec = CodecId::Silence;
            } else {
                EncodedAudio enc;
                if (!encoder->encode(pcm.data(), default_frame_samples, enc)) continue;
                out.codec = enc.codec;
                out.payload = std::move(enc.bytes);
            }
            {
                std::lock_guard<std::mutex> lock(out_mutex);
                if (playback_out.size() >= 16) playback_out.pop_front();
                playback_out.push_back(std::move(out));
            }
            if (wake_io) wake_io();
        }
        api.simple_free(stream);
    }
};

RemoteAudioEngine::RemoteAudioEngine(const std::string& runtime_dir, bool enable_playback, bool enable_mic,
                                     bool lossless, std::function<void()> wake_io)
    : impl_(std::make_unique<Impl>()) {
    impl_->runtime_dir = runtime_dir;
    impl_->want_playback = enable_playback;
    impl_->want_mic = enable_mic;
    impl_->lossless.store(lossless, std::memory_order_release);
    impl_->wake_io = std::move(wake_io);
}

RemoteAudioEngine::~RemoteAudioEngine() { stop(); }

bool RemoteAudioEngine::start() {
    if (!impl_ || (!impl_->want_playback && !impl_->want_mic) || !pulse_runtime_available()) return false;
    // Fast check whether a user PulseAudio or PipeWire-Pulse daemon is reachable.
    if (!run_pactl({"info"}, 800)) return false;

    const auto tag = random_hex_tag();
    if (impl_->want_playback) {
        const std::string name = "xgshell_out_" + tag;
        const auto id = run_pactl({
            "load-module", "module-null-sink",
            "sink_name=" + name,
            "rate=48000", "channels=2", "format=s16le",
        }, 1500);
        if (id && digits_only(*id)) {
            impl_->sink_name = name;
            impl_->sink_module_id = *id;
            impl_->capture_thread = std::thread([this] { impl_->capture_loop(); });
        }
    }
    if (impl_->want_mic && !impl_->runtime_dir.empty()) {
        const std::string fifo = impl_->runtime_dir + "/mic.fifo";
        if (::mkfifo(fifo.c_str(), 0600) == 0) {
            const std::string name = "xgshell_mic_" + tag;
            const auto id = run_pactl({
                "load-module", "module-pipe-source",
                "source_name=" + name,
                "file=" + fifo,
                "rate=48000", "channels=1", "format=s16le",
            }, 1500);
            if (id && digits_only(*id)) {
                impl_->source_name = name;
                impl_->source_module_id = *id;
                impl_->mic_fifo_path = fifo;
                impl_->mic_fifo_fd = s01::UniqueFd(::open(fifo.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC));
            } else {
                ::unlink(fifo.c_str());
            }
        }
    }
    return active_playback() || active_mic();
}

std::vector<std::pair<std::string, std::string>> RemoteAudioEngine::app_env() const {
    std::vector<std::pair<std::string, std::string>> env;
    if (!impl_) return env;
    if (!impl_->sink_name.empty()) env.emplace_back("PULSE_SINK", impl_->sink_name);
    if (!impl_->source_name.empty()) env.emplace_back("PULSE_SOURCE", impl_->source_name);
    return env;
}

bool RemoteAudioEngine::active_playback() const noexcept {
    return impl_ && !impl_->sink_module_id.empty();
}

bool RemoteAudioEngine::active_mic() const noexcept {
    return impl_ && !impl_->source_module_id.empty();
}

void RemoteAudioEngine::configure(const protocol::ParsedAudioConfig& cfg) {
    if (!impl_ || cfg.stream != 1) return;
    impl_->lossless.store(cfg.mode == 2, std::memory_order_release);
}

void RemoteAudioEngine::receive_mic(const protocol::ParsedAudioFrame& frame) {
    if (!impl_ || !active_mic() || frame.stream != 2) return;
    if (frame.codec == static_cast<std::uint8_t>(CodecId::Silence)) return;
    std::vector<std::int16_t> pcm;
    {
        std::lock_guard<std::mutex> lock(impl_->mic_mutex);
        if (!impl_->mic_decoder.decode(static_cast<CodecId>(frame.codec), frame.payload, frame.samples, pcm)) return;
    }
    if (!impl_->mic_fifo_fd && !impl_->mic_fifo_path.empty()) {
        impl_->mic_fifo_fd = s01::UniqueFd(::open(impl_->mic_fifo_path.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC));
    }
    if (impl_->mic_fifo_fd && !pcm.empty()) {
        const auto wrote = ::write(impl_->mic_fifo_fd.get(), pcm.data(), pcm.size() * sizeof(std::int16_t));
        if (wrote < 0 && errno != EAGAIN && errno != EINTR) impl_->mic_fifo_fd.reset();
    }
}

bool RemoteAudioEngine::pop_playback_frame(OutgoingAudioFrame& out) {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lock(impl_->out_mutex);
    if (impl_->playback_out.empty()) return false;
    out = std::move(impl_->playback_out.front());
    impl_->playback_out.pop_front();
    return true;
}

void RemoteAudioEngine::stop() {
    if (!impl_) return;
    impl_->stop_flag.store(true, std::memory_order_release);
    if (!impl_->sink_module_id.empty()) {
        (void)run_pactl({"unload-module", impl_->sink_module_id}, 1000);
        impl_->sink_module_id.clear();
    }
    if (impl_->capture_thread.joinable()) impl_->capture_thread.join();
    impl_->mic_fifo_fd.reset();
    if (!impl_->source_module_id.empty()) {
        (void)run_pactl({"unload-module", impl_->source_module_id}, 1000);
        impl_->source_module_id.clear();
    }
    if (!impl_->mic_fifo_path.empty()) {
        ::unlink(impl_->mic_fifo_path.c_str());
        impl_->mic_fifo_path.clear();
    }
}

}  // namespace xgshell::audio
