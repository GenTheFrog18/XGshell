#include "xgshell/audio/audio_device.hpp"

#include "common/posix_utils.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <mutex>

namespace xgshell::audio {
namespace {

using Clock = std::chrono::steady_clock;

constexpr int pa_sample_s16le = 3;
constexpr int pa_context_ready = 4;
constexpr int pa_context_failed = 5;
constexpr int pa_context_terminated = 6;
constexpr int pa_stream_ready = 2;
constexpr int pa_stream_failed = 3;
constexpr int pa_stream_terminated = 4;
constexpr std::uint32_t pa_stream_variable_rate = 0x0080U;
constexpr std::uint32_t pa_stream_adjust_latency = 0x2000U;
constexpr std::uint32_t pa_invalid_index = 0xFFFFFFFFU;
constexpr int pa_seek_relative = 0;
constexpr std::size_t spsc_ring_frames = 32768U; // 682 ms at 48 kHz (power of 2)
constexpr std::size_t spsc_ring_mask = spsc_ring_frames - 1U;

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

struct PaThreadedMainloop;
struct PaMainloopApi;
struct PaContext;
struct PaStream;
struct PaOperation;

using PaContextNotifyCb = void (*)(PaContext*, void*);
using PaContextIndexCb = void (*)(PaContext*, std::uint32_t, void*);
using PaContextSuccessCb = void (*)(PaContext*, int, void*);
using PaStreamNotifyCb = void (*)(PaStream*, void*);
using PaStreamRequestCb = void (*)(PaStream*, std::size_t, void*);
using PaFreeCb = void (*)(void*);

struct PulseAsyncApi {
    void* handle = nullptr;
    PaThreadedMainloop* (*ml_new)() = nullptr;
    int (*ml_start)(PaThreadedMainloop*) = nullptr;
    void (*ml_stop)(PaThreadedMainloop*) = nullptr;
    void (*ml_free)(PaThreadedMainloop*) = nullptr;
    void (*ml_lock)(PaThreadedMainloop*) = nullptr;
    void (*ml_unlock)(PaThreadedMainloop*) = nullptr;
    void (*ml_wait)(PaThreadedMainloop*) = nullptr;
    void (*ml_signal)(PaThreadedMainloop*, int) = nullptr;
    PaMainloopApi* (*ml_get_api)(PaThreadedMainloop*) = nullptr;

    PaContext* (*ctx_new)(PaMainloopApi*, const char*) = nullptr;
    int (*ctx_connect)(PaContext*, const char*, int, const void*) = nullptr;
    void (*ctx_disconnect)(PaContext*) = nullptr;
    void (*ctx_unref)(PaContext*) = nullptr;
    void (*ctx_set_state_cb)(PaContext*, PaContextNotifyCb, void*) = nullptr;
    int (*ctx_get_state)(const PaContext*) = nullptr;
    PaOperation* (*ctx_load_module)(PaContext*, const char*, const char*, PaContextIndexCb, void*) = nullptr;
    PaOperation* (*ctx_unload_module)(PaContext*, std::uint32_t, PaContextSuccessCb, void*) = nullptr;
    void (*op_unref)(PaOperation*) = nullptr;

    PaStream* (*stream_new)(PaContext*, const char*, const PaSampleSpec*, const void*) = nullptr;
    void (*stream_unref)(PaStream*) = nullptr;
    int (*stream_disconnect)(PaStream*) = nullptr;
    void (*stream_set_state_cb)(PaStream*, PaStreamNotifyCb, void*) = nullptr;
    int (*stream_get_state)(const PaStream*) = nullptr;
    void (*stream_set_read_cb)(PaStream*, PaStreamRequestCb, void*) = nullptr;
    void (*stream_set_write_cb)(PaStream*, PaStreamRequestCb, void*) = nullptr;
    int (*stream_connect_playback)(PaStream*, const char*, const PaBufferAttr*, std::uint32_t,
                                   const void*, PaStream*) = nullptr;
    int (*stream_connect_record)(PaStream*, const char*, const PaBufferAttr*, std::uint32_t) = nullptr;
    int (*stream_peek)(PaStream*, const void**, std::size_t*) = nullptr;
    int (*stream_drop)(PaStream*) = nullptr;
    int (*stream_begin_write)(PaStream*, void**, std::size_t*) = nullptr;
    int (*stream_cancel_write)(PaStream*) = nullptr;
    std::size_t (*stream_writable_size)(const PaStream*) = nullptr;
    int (*stream_write)(PaStream*, const void*, std::size_t, PaFreeCb, std::int64_t, int) = nullptr;
    PaOperation* (*stream_update_sample_rate)(PaStream*, std::uint32_t, PaContextSuccessCb, void*) = nullptr;
    bool loaded = false;
};

const PulseAsyncApi& pulse_api() noexcept {
    static PulseAsyncApi api;
    static std::once_flag once;
    std::call_once(once, [] {
        api.handle = ::dlopen("libpulse.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (!api.handle) return;
        const bool ok =
            common::resolve_symbol(api.handle, "pa_threaded_mainloop_new", api.ml_new) &&
            common::resolve_symbol(api.handle, "pa_threaded_mainloop_start", api.ml_start) &&
            common::resolve_symbol(api.handle, "pa_threaded_mainloop_stop", api.ml_stop) &&
            common::resolve_symbol(api.handle, "pa_threaded_mainloop_free", api.ml_free) &&
            common::resolve_symbol(api.handle, "pa_threaded_mainloop_lock", api.ml_lock) &&
            common::resolve_symbol(api.handle, "pa_threaded_mainloop_unlock", api.ml_unlock) &&
            common::resolve_symbol(api.handle, "pa_threaded_mainloop_wait", api.ml_wait) &&
            common::resolve_symbol(api.handle, "pa_threaded_mainloop_signal", api.ml_signal) &&
            common::resolve_symbol(api.handle, "pa_threaded_mainloop_get_api", api.ml_get_api) &&
            common::resolve_symbol(api.handle, "pa_context_new", api.ctx_new) &&
            common::resolve_symbol(api.handle, "pa_context_connect", api.ctx_connect) &&
            common::resolve_symbol(api.handle, "pa_context_disconnect", api.ctx_disconnect) &&
            common::resolve_symbol(api.handle, "pa_context_unref", api.ctx_unref) &&
            common::resolve_symbol(api.handle, "pa_context_set_state_callback", api.ctx_set_state_cb) &&
            common::resolve_symbol(api.handle, "pa_context_get_state", api.ctx_get_state) &&
            common::resolve_symbol(api.handle, "pa_context_load_module", api.ctx_load_module) &&
            common::resolve_symbol(api.handle, "pa_context_unload_module", api.ctx_unload_module) &&
            common::resolve_symbol(api.handle, "pa_operation_unref", api.op_unref) &&
            common::resolve_symbol(api.handle, "pa_stream_new", api.stream_new) &&
            common::resolve_symbol(api.handle, "pa_stream_unref", api.stream_unref) &&
            common::resolve_symbol(api.handle, "pa_stream_disconnect", api.stream_disconnect) &&
            common::resolve_symbol(api.handle, "pa_stream_set_state_callback", api.stream_set_state_cb) &&
            common::resolve_symbol(api.handle, "pa_stream_get_state", api.stream_get_state) &&
            common::resolve_symbol(api.handle, "pa_stream_set_read_callback", api.stream_set_read_cb) &&
            common::resolve_symbol(api.handle, "pa_stream_set_write_callback", api.stream_set_write_cb) &&
            common::resolve_symbol(api.handle, "pa_stream_connect_playback", api.stream_connect_playback) &&
            common::resolve_symbol(api.handle, "pa_stream_connect_record", api.stream_connect_record) &&
            common::resolve_symbol(api.handle, "pa_stream_peek", api.stream_peek) &&
            common::resolve_symbol(api.handle, "pa_stream_drop", api.stream_drop) &&
            common::resolve_symbol(api.handle, "pa_stream_begin_write", api.stream_begin_write) &&
            common::resolve_symbol(api.handle, "pa_stream_cancel_write", api.stream_cancel_write) &&
            common::resolve_symbol(api.handle, "pa_stream_writable_size", api.stream_writable_size) &&
            common::resolve_symbol(api.handle, "pa_stream_write", api.stream_write);
        if (!ok) {
            ::dlclose(api.handle);
            api.handle = nullptr;
            return;
        }
        (void)common::resolve_symbol(api.handle, "pa_stream_update_sample_rate", api.stream_update_sample_rate);
        api.loaded = true;
    });
    return api;
}

std::uint64_t now_us() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

std::string random_hex_tag() {
    std::array<std::uint8_t, 8> raw{};
    if (!common::fill_random(raw)) {
        const auto t = now_us();
        std::memcpy(raw.data(), &t, sizeof(t));
    }
    return common::hex_encode(raw);
}

// Manages an async libpulse threaded mainloop and context with instant non-blocking teardown.
class PulseSession {
public:
    ~PulseSession() { close(); }

    bool open(const char* app_name) {
        const auto& api = pulse_api();
        if (!api.loaded) return false;
        ml_ = api.ml_new();
        if (!ml_) return false;
        ctx_ = api.ctx_new(api.ml_get_api(ml_), app_name);
        if (!ctx_) {
            close();
            return false;
        }
        api.ctx_set_state_cb(ctx_, &on_ctx_state, ml_);
        if (api.ml_start(ml_) < 0) {
            close();
            return false;
        }
        started_ = true;
        api.ml_lock(ml_);
        if (api.ctx_connect(ctx_, nullptr, 0, nullptr) < 0) {
            api.ml_unlock(ml_);
            close();
            return false;
        }
        for (;;) {
            const int st = api.ctx_get_state(ctx_);
            if (st == pa_context_ready) break;
            if (st == pa_context_failed || st == pa_context_terminated) {
                api.ml_unlock(ml_);
                close();
                return false;
            }
            api.ml_wait(ml_);
        }
        api.ml_unlock(ml_);
        return true;
    }

    void close() {
        const auto& api = pulse_api();
        if (!api.loaded || !ml_) return;
        if (started_) {
            api.ml_lock(ml_);
            if (ctx_) {
                api.ctx_set_state_cb(ctx_, nullptr, nullptr);
                api.ctx_disconnect(ctx_);
            }
            api.ml_unlock(ml_);
            // Call pa_threaded_mainloop_stop unlocked to avoid self-deadlock.
            api.ml_stop(ml_);
            started_ = false;
        }
        if (ctx_) {
            api.ctx_unref(ctx_);
            ctx_ = nullptr;
        }
        api.ml_free(ml_);
        ml_ = nullptr;
    }

    void lock() { pulse_api().ml_lock(ml_); }
    void unlock() { pulse_api().ml_unlock(ml_); }
    void wait() { pulse_api().ml_wait(ml_); }
    PaThreadedMainloop* mainloop() const noexcept { return ml_; }
    PaContext* context() const noexcept { return ctx_; }
    bool active() const noexcept { return ml_ && ctx_ && started_; }

    std::uint32_t load_module(const char* name, const char* args) {
        if (!active()) return pa_invalid_index;
        const auto& api = pulse_api();
        struct State { PaThreadedMainloop* ml; std::uint32_t idx; bool done; } st{ml_, pa_invalid_index, false};
        lock();
        PaOperation* op = api.ctx_load_module(ctx_, name, args,
            [](PaContext*, std::uint32_t idx, void* ud) {
                auto* s = static_cast<State*>(ud);
                s->idx = idx;
                s->done = true;
                pulse_api().ml_signal(s->ml, 0);
            }, &st);
        if (op) {
            while (!st.done && api.ctx_get_state(ctx_) == pa_context_ready) wait();
            api.op_unref(op);
        }
        unlock();
        return st.idx;
    }

    void unload_module(std::uint32_t idx) {
        if (!active() || idx == pa_invalid_index) return;
        const auto& api = pulse_api();
        struct State { PaThreadedMainloop* ml; bool done; } st{ml_, false};
        lock();
        PaOperation* op = api.ctx_unload_module(ctx_, idx,
            [](PaContext*, int, void* ud) {
                auto* s = static_cast<State*>(ud);
                s->done = true;
                pulse_api().ml_signal(s->ml, 0);
            }, &st);
        if (op) {
            while (!st.done && api.ctx_get_state(ctx_) == pa_context_ready) wait();
            api.op_unref(op);
        }
        unlock();
    }

    void stop_stream(PaStream*& stream) {
        if (!stream) return;
        const auto& api = pulse_api();
        if (active()) lock();
        api.stream_set_state_cb(stream, nullptr, nullptr);
        api.stream_set_read_cb(stream, nullptr, nullptr);
        api.stream_set_write_cb(stream, nullptr, nullptr);
        (void)api.stream_disconnect(stream);
        api.stream_unref(stream);
        stream = nullptr;
        if (active()) unlock();
    }

private:
    static void on_ctx_state(PaContext*, void* ud) {
        pulse_api().ml_signal(static_cast<PaThreadedMainloop*>(ud), 0);
    }

    PaThreadedMainloop* ml_ = nullptr;
    PaContext* ctx_ = nullptr;
    bool started_ = false;
};

void on_stream_state(PaStream*, void* ud) {
    pulse_api().ml_signal(static_cast<PaThreadedMainloop*>(ud), 0);
}

bool wait_stream_ready(PulseSession& pulse, PaStream* stream) {
    const auto& api = pulse_api();
    for (;;) {
        const int st = api.stream_get_state(stream);
        if (st == pa_stream_ready) return true;
        if (st == pa_stream_failed || st == pa_stream_terminated) return false;
        if (api.ctx_get_state(pulse.context()) != pa_context_ready) return false;
        pulse.wait();
    }
}

struct ByteAccum {
    std::vector<std::uint8_t> data;
    std::size_t head = 0;

    std::size_t size() const noexcept { return data.size() - head; }
    const std::uint8_t* ptr() const noexcept { return data.data() + head; }

    void append(const void* src, std::size_t n) {
        if (src) {
            const auto* b = static_cast<const std::uint8_t*>(src);
            data.insert(data.end(), b, b + n);
        } else {
            data.insert(data.end(), n, 0);
        }
    }

    void consume(std::size_t n) {
        head += n;
        if (head >= data.size()) {
            data.clear();
            head = 0;
        } else if (head >= 16384U) {
            const std::size_t rem = data.size() - head;
            std::memmove(data.data(), data.data() + head, rem);
            data.resize(rem);
            head = 0;
        }
    }
};

// Lock-free single-producer single-consumer PCM ring buffer shared by stereo playback and mono mic.
template <unsigned Channels>
class SpscPcmRing {
public:
    std::size_t available() const noexcept {
        return write_pos_.load(std::memory_order_acquire) - read_pos_.load(std::memory_order_acquire);
    }

    void reset() noexcept {
        read_pos_.store(0, std::memory_order_relaxed);
        write_pos_.store(0, std::memory_order_release);
    }

    std::size_t push(const std::int16_t* samples, std::size_t frames) noexcept {
        const std::size_t w = write_pos_.load(std::memory_order_relaxed);
        const std::size_t r = read_pos_.load(std::memory_order_acquire);
        const std::size_t free_frames = spsc_ring_frames - (w - r);
        const std::size_t take = std::min(frames, free_frames);
        if (take == 0) return 0;
        const std::size_t idx = w & spsc_ring_mask;
        const std::size_t first = std::min(take, spsc_ring_frames - idx);
        std::memcpy(buf_.data() + idx * Channels, samples, first * Channels * sizeof(std::int16_t));
        if (take > first) {
            std::memcpy(buf_.data(), samples + first * Channels, (take - first) * Channels * sizeof(std::int16_t));
        }
        write_pos_.store(w + take, std::memory_order_release);
        return take;
    }

    std::size_t pop(std::int16_t* dst, std::size_t frames, bool muted) noexcept {
        const std::size_t r = read_pos_.load(std::memory_order_relaxed);
        const std::size_t w = write_pos_.load(std::memory_order_acquire);
        const std::size_t avail = w - r;
        const std::size_t take = std::min(frames, avail);
        if (take == 0) return 0;
        if (muted) {
            std::memset(dst, 0, take * Channels * sizeof(std::int16_t));
        } else {
            const std::size_t idx = r & spsc_ring_mask;
            const std::size_t first = std::min(take, spsc_ring_frames - idx);
            std::memcpy(dst, buf_.data() + idx * Channels, first * Channels * sizeof(std::int16_t));
            if (take > first) {
                std::memcpy(dst + first * Channels, buf_.data(), (take - first) * Channels * sizeof(std::int16_t));
            }
        }
        read_pos_.store(r + take, std::memory_order_release);
        return take;
    }

    void skip(std::size_t frames) noexcept {
        const std::size_t r = read_pos_.load(std::memory_order_relaxed);
        const std::size_t w = write_pos_.load(std::memory_order_acquire);
        read_pos_.store(r + std::min(frames, w - r), std::memory_order_release);
    }

private:
    alignas(64) std::atomic<std::size_t> write_pos_{0};
    alignas(64) std::atomic<std::size_t> read_pos_{0};
    std::array<std::int16_t, spsc_ring_frames * Channels> buf_{};
};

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
    std::atomic<bool> pb_open{false};
    std::atomic<bool> pb_starved{true};
    std::atomic<bool> pb_primed{false};
    std::atomic<std::uint16_t> pb_frame_samples{hifi_frame_samples};

    PulseSession pulse;
    PaStream* pb_stream = nullptr;
    PaStream* mic_stream = nullptr;

    // Producer-only playback decode state (touched only on SSH I/O thread).
    AudioDecoder pb_decoder{default_sample_rate, 2};
    std::uint32_t pb_last_seq = 0;
    bool pb_have_seq = false;

    SpscPcmRing<2> pb_ring;

    // Consumer-only drift control state (touched only inside PulseAudio mainloop lock).
    double pb_ema_fill = 0.0;
    unsigned pb_drift_ticks = 0;
    std::uint32_t pb_cur_rate = default_sample_rate;
    std::array<std::int16_t, 2> pb_last_sample{0, 0};
    bool pb_need_fade_out = false;

    std::mutex mic_mutex;
    std::deque<OutgoingAudioFrame> mic_out;
    std::unique_ptr<AudioEncoder> mic_encoder;
    SilenceGate mic_gate{60, mic_quiet_floor_pcm};
    std::array<std::int16_t, default_frame_samples> mic_preroll{};
    bool mic_has_preroll = false;
    ByteAccum mic_accum;
    std::uint32_t mic_seq = 0;
    std::uint32_t mic_ts = 0;

    void adjust_clock_drift_locked(PaStream* s, std::size_t avail_frames, std::size_t frame_samples) {
        const auto& api = pulse_api();
        if (!api.stream_update_sample_rate) return;
        const double target = static_cast<double>(frame_samples) * 1.5;
        if (pb_ema_fill <= 0.0) pb_ema_fill = static_cast<double>(avail_frames);
        else pb_ema_fill = pb_ema_fill * 0.90 + static_cast<double>(avail_frames) * 0.10;
        if (++pb_drift_ticks < 10U) return;
        pb_drift_ticks = 0;
        const double err = pb_ema_fill - target;
        const double deadband = static_cast<double>(frame_samples) * 0.45;
        std::uint32_t desired = default_sample_rate;
        if (err > deadband || err < -deadband) {
            const double delta = std::clamp((err / static_cast<double>(default_sample_rate)) * 320.0, -240.0, 240.0);
            desired = static_cast<std::uint32_t>(static_cast<double>(default_sample_rate) + delta);
        }
        if (desired != pb_cur_rate &&
            (desired > pb_cur_rate ? desired - pb_cur_rate : pb_cur_rate - desired) >= 12U) {
            PaOperation* op = api.stream_update_sample_rate(s, desired, nullptr, nullptr);
            if (op) api.op_unref(op);
            pb_cur_rate = desired;
        }
    }

    // Must be called with pulse.lock() held (from write callback or starve-kick).
    void drain_to_pulse_locked(PaStream* s, std::size_t max_bytes) {
        if (!s || stop_flag.load(std::memory_order_acquire) || max_bytes < 4U) return;
        const auto& api = pulse_api();
        if (api.stream_get_state(s) != pa_stream_ready) return;
        const std::size_t frame_samples = pb_frame_samples.load(std::memory_order_acquire);
        const std::size_t prebuf_frames = std::max<std::size_t>(frame_samples, 960U);
        const std::size_t max_backlog = default_sample_rate / 4U; // 250 ms hard lip-sync cap
        std::size_t avail = pb_ring.available();
        if (!pb_primed.load(std::memory_order_acquire)) {
            if (avail < prebuf_frames) {
                pb_starved.store(true, std::memory_order_release);
                return;
            }
            pb_primed.store(true, std::memory_order_release);
        }
        // Trim severe network-burst lag cleanly back to target fill on the consumer side.
        if (avail > max_backlog) {
            const std::size_t target = std::max<std::size_t>(frame_samples * 2U, 1440U);
            if (avail > target) {
                pb_ring.skip(avail - target);
                avail = pb_ring.available();
                pb_ema_fill = static_cast<double>(avail);
            }
        }
        if (avail == 0) {
            if (pb_need_fade_out) {
                // Write a short 5 ms fade-to-zero ramp so underruns never pop or hiss.
                constexpr std::size_t fade_frames = 240U;
                std::size_t chunk = std::min(max_bytes & ~std::size_t{3U}, fade_frames * 4U);
                void* dst_void = nullptr;
                if (chunk >= 4U && api.stream_begin_write(s, &dst_void, &chunk) == 0 && dst_void && chunk >= 4U) {
                    const std::size_t n = std::min(chunk / 4U, fade_frames);
                    auto* out = static_cast<std::int16_t*>(dst_void);
                    for (std::size_t i = 0; i < n; ++i) {
                        const float g = 1.0f - static_cast<float>(i + 1U) / static_cast<float>(n);
                        out[i * 2U] = static_cast<std::int16_t>(static_cast<float>(pb_last_sample[0]) * g);
                        out[i * 2U + 1U] = static_cast<std::int16_t>(static_cast<float>(pb_last_sample[1]) * g);
                    }
                    if (api.stream_write(s, dst_void, n * 4U, nullptr, 0, pa_seek_relative) < 0) {
                        (void)api.stream_cancel_write(s);
                    }
                }
                pb_need_fade_out = false;
                pb_last_sample = {0, 0};
            }
            pb_primed.store(false, std::memory_order_release);
            pb_starved.store(true, std::memory_order_release);
            return;
        }

        adjust_clock_drift_locked(s, avail, frame_samples);
        const bool muted = playback_muted.load(std::memory_order_acquire);
        std::size_t rem_frames = std::min(max_bytes / 4U, avail);
        while (rem_frames > 0 && !stop_flag.load(std::memory_order_acquire)) {
            void* dst_void = nullptr;
            std::size_t chunk_bytes = rem_frames * 4U;
            if (api.stream_begin_write(s, &dst_void, &chunk_bytes) < 0 || !dst_void || chunk_bytes < 4U) break;
            const std::size_t want_frames = std::min(rem_frames, chunk_bytes / 4U);
            auto* dst = static_cast<std::int16_t*>(dst_void);
            const std::size_t got = pb_ring.pop(dst, want_frames, muted);
            if (got == 0) {
                (void)api.stream_cancel_write(s);
                break;
            }
            pb_last_sample[0] = dst[(got - 1U) * 2U];
            pb_last_sample[1] = dst[(got - 1U) * 2U + 1U];
            pb_need_fade_out = !muted;
            if (api.stream_write(s, dst_void, got * 4U, nullptr, 0, pa_seek_relative) < 0) {
                (void)api.stream_cancel_write(s);
                break;
            }
            rem_frames -= got;
        }
        pb_starved.store(false, std::memory_order_release);
    }

    static void on_pb_write(PaStream* s, std::size_t requested_bytes, void* ud) {
        static_cast<Impl*>(ud)->drain_to_pulse_locked(s, requested_bytes);
    }

    void queue_mic_frame(const std::int16_t* samples, bool is_silence) {
        OutgoingAudioFrame out;
        out.stream = 2;
        out.sequence = ++mic_seq;
        out.timestamp = (mic_ts += default_frame_samples);
        out.samples = default_frame_samples;
        if (is_silence) {
            out.codec = CodecId::Silence;
        } else {
            EncodedAudio enc;
            if (!mic_encoder->encode(samples, default_frame_samples, enc)) return;
            out.codec = enc.codec;
            out.payload = std::move(enc.bytes);
        }
        {
            std::lock_guard<std::mutex> lock(mic_mutex);
            if (mic_out.size() >= 32) mic_out.pop_front();
            mic_out.push_back(std::move(out));
        }
        if (wake_io) wake_io();
    }

    static void on_mic_read(PaStream* s, std::size_t, void* ud) {
        auto* self = static_cast<Impl*>(ud);
        if (self->stop_flag.load(std::memory_order_acquire)) return;
        const auto& api = pulse_api();
        constexpr std::size_t frame_bytes = static_cast<std::size_t>(default_frame_samples) * sizeof(std::int16_t);
        std::array<std::int16_t, default_frame_samples> pcm{};
        for (;;) {
            const void* data = nullptr;
            std::size_t nbytes = 0;
            if (api.stream_peek(s, &data, &nbytes) < 0 || nbytes == 0) break;
            self->mic_accum.append(data, nbytes);
            (void)api.stream_drop(s);
            while (self->mic_accum.size() >= frame_bytes && !self->stop_flag.load(std::memory_order_acquire)) {
                std::memcpy(pcm.data(), self->mic_accum.ptr(), frame_bytes);
                self->mic_accum.consume(frame_bytes);
                if (self->mic_muted.load(std::memory_order_acquire)) {
                    pcm.fill(0);
                } else {
                    soft_limit_pcm(pcm.data(), pcm.size());
                }
                const bool was_idle = self->mic_gate.idle();
                bool entered_idle = false;
                const bool send = self->mic_gate.observe(pcm.data(), pcm.size(), entered_idle);
                if (!send && !entered_idle) {
                    self->mic_preroll = pcm;
                    self->mic_has_preroll = true;
                    continue;
                }
                if (was_idle && send && self->mic_has_preroll) {
                    // Emit 10 ms pre-roll on wake so sharp clap attacks never get chopped off.
                    self->queue_mic_frame(self->mic_preroll.data(), false);
                    self->mic_has_preroll = false;
                }
                self->queue_mic_frame(pcm.data(), entered_idle);
            }
        }
    }

    bool ensure_playback_stream() {
        if (pb_open.load(std::memory_order_acquire) || !pulse.active()) return pb_open.load(std::memory_order_acquire);
        const auto& api = pulse_api();
        const std::uint32_t frame_bytes =
            static_cast<std::uint32_t>(pb_frame_samples.load(std::memory_order_acquire)) * 2U * sizeof(std::int16_t);
        const PaSampleSpec spec{pa_sample_s16le, default_sample_rate, 2};
        const PaBufferAttr attr{frame_bytes * 8U, frame_bytes * 3U, frame_bytes, frame_bytes / 2U, 0xFFFFFFFFU};
        pulse.lock();
        if (pb_stream) {
            pulse.unlock();
            return true;
        }
        PaStream* s = api.stream_new(pulse.context(), "XGshell App Audio", &spec, nullptr);
        if (!s) {
            pulse.unlock();
            return false;
        }
        api.stream_set_state_cb(s, &on_stream_state, pulse.mainloop());
        api.stream_set_write_cb(s, &on_pb_write, this);
        const std::uint32_t flags = pa_stream_adjust_latency | pa_stream_variable_rate;
        if (api.stream_connect_playback(s, nullptr, &attr, flags, nullptr, nullptr) < 0 ||
            !wait_stream_ready(pulse, s)) {
            api.stream_set_state_cb(s, nullptr, nullptr);
            api.stream_set_write_cb(s, nullptr, nullptr);
            (void)api.stream_disconnect(s);
            api.stream_unref(s);
            pulse.unlock();
            return false;
        }
        pb_stream = s;
        pb_cur_rate = default_sample_rate;
        pb_open.store(true, std::memory_order_release);
        pulse.unlock();
        return true;
    }

    void start_mic() {
        if (!pulse.active()) return;
        const auto& api = pulse_api();
        mic_encoder = std::make_unique<AudioEncoder>(default_sample_rate, 1, lossless, default_mic_bitrate);
        const std::uint32_t frame_bytes = default_frame_samples * sizeof(std::int16_t);
        const PaSampleSpec spec{pa_sample_s16le, default_sample_rate, 1};
        // Generous 240 ms maxlength prevents PipeWire/ALSA block overflows during loud bursts.
        const PaBufferAttr attr{frame_bytes * 24U, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, frame_bytes};
        pulse.lock();
        PaStream* s = api.stream_new(pulse.context(), "XGshell Microphone", &spec, nullptr);
        if (!s) {
            pulse.unlock();
            return;
        }
        api.stream_set_state_cb(s, &on_stream_state, pulse.mainloop());
        api.stream_set_read_cb(s, &on_mic_read, this);
        if (api.stream_connect_record(s, nullptr, &attr, pa_stream_adjust_latency) < 0 ||
            !wait_stream_ready(pulse, s)) {
            api.stream_set_state_cb(s, nullptr, nullptr);
            api.stream_set_read_cb(s, nullptr, nullptr);
            (void)api.stream_disconnect(s);
            api.stream_unref(s);
            pulse.unlock();
            return;
        }
        mic_stream = s;
        pulse.unlock();
    }
};

LocalAudioEngine::LocalAudioEngine(bool enable_playback, bool enable_mic, bool lossless,
                                   std::function<void()> wake_io)
    : impl_(std::make_unique<Impl>()) {
    impl_->enable_playback = enable_playback;
    impl_->enable_mic = enable_mic;
    impl_->lossless = lossless;
    impl_->wake_io = std::move(wake_io);
    if ((!enable_playback && !enable_mic) || !impl_->pulse.open("xgshell")) return;
    if (enable_mic) impl_->start_mic();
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
    const std::uint16_t fs = (cfg.frame_samples == default_frame_samples || cfg.frame_samples == hifi_frame_samples)
        ? cfg.frame_samples : hifi_frame_samples;
    impl_->pb_frame_samples.store(fs, std::memory_order_release);
    if (impl_->pulse.active()) impl_->pulse.lock();
    impl_->pb_ring.reset();
    impl_->pb_ema_fill = 0.0;
    impl_->pb_drift_ticks = 0;
    impl_->pb_need_fade_out = false;
    impl_->pb_last_sample = {0, 0};
    impl_->pb_primed.store(false, std::memory_order_release);
    impl_->pb_starved.store(true, std::memory_order_release);
    if (impl_->pulse.active()) impl_->pulse.unlock();
    impl_->pb_have_seq = false;
}

void LocalAudioEngine::receive_playback(const protocol::ParsedAudioFrame& frame) {
    if (!impl_ || !impl_->enable_playback || frame.stream != 1) return;
    const auto codec = static_cast<CodecId>(frame.codec);
    if (codec == CodecId::Silence) return;
    if (frame.samples == 0 || frame.samples > hifi_frame_samples) return;
    if (frame.samples == default_frame_samples || frame.samples == hifi_frame_samples) {
        impl_->pb_frame_samples.store(frame.samples, std::memory_order_release);
    }

    // Zero-allocation decode on stack straight into the lock-free SPSC PCM ring.
    std::array<std::int16_t, hifi_frame_samples * 2U> pcm{};
    if (impl_->pb_have_seq && frame.sequence > impl_->pb_last_seq + 1U &&
        frame.sequence - impl_->pb_last_seq <= 3U) {
        for (std::uint32_t gap = impl_->pb_last_seq + 1U; gap < frame.sequence; ++gap) {
            if (impl_->pb_decoder.conceal_loss_into(frame.samples, pcm.data(), pcm.size())) {
                (void)impl_->pb_ring.push(pcm.data(), frame.samples);
            }
        }
    }
    if (!impl_->pb_decoder.decode_into(codec, frame.payload, frame.samples, pcm.data(), pcm.size())) return;
    impl_->pb_last_seq = frame.sequence;
    impl_->pb_have_seq = true;
    (void)impl_->pb_ring.push(pcm.data(), frame.samples);

    if (!impl_->pb_open.load(std::memory_order_acquire)) {
        (void)impl_->ensure_playback_stream();
    }
    // Kick PulseAudio only when recovering from silence/starvation so steady playback is 100% lock-free.
    const std::size_t prebuf = std::max<std::size_t>(frame.samples, 960U);
    if (impl_->pb_starved.load(std::memory_order_acquire) &&
        impl_->pb_ring.available() >= prebuf &&
        impl_->pb_open.load(std::memory_order_acquire) && impl_->pulse.active()) {
        const auto& api = pulse_api();
        impl_->pulse.lock();
        if (impl_->pb_stream && api.stream_get_state(impl_->pb_stream) == pa_stream_ready) {
            const std::size_t writable = api.stream_writable_size(impl_->pb_stream);
            if (writable >= 4U && writable != static_cast<std::size_t>(-1)) {
                impl_->drain_to_pulse_locked(impl_->pb_stream, writable);
            }
        }
        impl_->pulse.unlock();
    }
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
    impl_->pb_open.store(false, std::memory_order_release);
    impl_->pulse.stop_stream(impl_->mic_stream);
    impl_->pulse.stop_stream(impl_->pb_stream);
    impl_->pulse.close();
}

struct RemoteAudioEngine::Impl {
    std::string runtime_dir;
    bool want_playback = false;
    bool want_mic = false;
    std::atomic<bool> lossless{false};
    std::atomic<std::uint16_t> frame_samples{hifi_frame_samples};
    std::atomic<std::uint32_t> bitrate{hifi_stereo_bitrate};
    std::function<void()> wake_io;
    std::atomic<bool> stop_flag{false};

    PulseSession pulse;
    PaStream* capture_stream = nullptr;
    PaStream* mic_play_stream = nullptr;
    std::string sink_name;
    std::uint32_t sink_module_id = pa_invalid_index;
    std::string mic_sink_name;
    std::uint32_t mic_sink_module_id = pa_invalid_index;
    std::string source_name;
    std::uint32_t source_module_id = pa_invalid_index;

    std::mutex out_mutex;
    std::deque<OutgoingAudioFrame> playback_out;

    // Producer-only mic decode state feeding a real-time clocked PulseAudio virtual mic.
    AudioDecoder mic_decoder{default_sample_rate, 1};
    SpscPcmRing<1> mic_ring;
    std::atomic<bool> mic_stream_open{false};

    std::unique_ptr<AudioEncoder> encoder;
    bool cur_lossless = false;
    std::uint32_t cur_bitrate = hifi_stereo_bitrate;
    SilenceGate gate{25, quiet_floor_pcm};
    ByteAccum accum;
    std::uint32_t seq = 0;
    std::uint32_t ts = 0;

    static void on_capture_read(PaStream* s, std::size_t, void* ud) {
        auto* self = static_cast<Impl*>(ud);
        if (self->stop_flag.load(std::memory_order_acquire)) return;
        const auto& api = pulse_api();
        std::array<std::int16_t, hifi_frame_samples * 2U> pcm{};
        for (;;) {
            const void* data = nullptr;
            std::size_t nbytes = 0;
            if (api.stream_peek(s, &data, &nbytes) < 0 || nbytes == 0) break;
            self->accum.append(data, nbytes);
            (void)api.stream_drop(s);
            const std::uint16_t fs = self->frame_samples.load(std::memory_order_acquire);
            const std::size_t sample_count = static_cast<std::size_t>(fs) * 2U;
            const std::size_t frame_bytes = sample_count * sizeof(std::int16_t);
            self->gate.set_holdover(fs >= hifi_frame_samples ? 25U : 50U);
            while (self->accum.size() >= frame_bytes && !self->stop_flag.load(std::memory_order_acquire)) {
                std::memcpy(pcm.data(), self->accum.ptr(), frame_bytes);
                self->accum.consume(frame_bytes);
                const bool want_ll = self->lossless.load(std::memory_order_acquire);
                const std::uint32_t want_br = self->bitrate.load(std::memory_order_acquire);
                if (want_ll != self->cur_lossless || want_br != self->cur_bitrate || !self->encoder) {
                    self->cur_lossless = want_ll;
                    self->cur_bitrate = want_br;
                    self->encoder = std::make_unique<AudioEncoder>(
                        default_sample_rate, 2, self->cur_lossless, self->cur_bitrate);
                }
                bool entered_idle = false;
                const bool send = self->gate.observe(pcm.data(), sample_count, entered_idle);
                self->ts += fs;
                if (!send && !entered_idle) continue;
                OutgoingAudioFrame out;
                out.stream = 1;
                out.sequence = ++self->seq;
                out.timestamp = self->ts;
                out.samples = fs;
                if (entered_idle) {
                    out.codec = CodecId::Silence;
                } else {
                    EncodedAudio enc;
                    if (!self->encoder->encode(pcm.data(), fs, enc)) continue;
                    out.codec = enc.codec;
                    out.payload = std::move(enc.bytes);
                }
                {
                    std::lock_guard<std::mutex> lock(self->out_mutex);
                    if (self->playback_out.size() >= 16) self->playback_out.pop_front();
                    self->playback_out.push_back(std::move(out));
                }
                if (self->wake_io) self->wake_io();
            }
        }
    }

    static void on_mic_play_write(PaStream* s, std::size_t requested_bytes, void* ud) {
        auto* self = static_cast<Impl*>(ud);
        if (!s || self->stop_flag.load(std::memory_order_acquire) || requested_bytes < 2U) return;
        const auto& api = pulse_api();
        if (api.stream_get_state(s) != pa_stream_ready) return;
        // Keep virtual mic clocked continuously (silence when idle, instant PCM on claps/voice).
        const std::size_t avail = self->mic_ring.available();
        if (avail > default_sample_rate / 5U) {
            self->mic_ring.skip(avail - default_frame_samples * 2U);
        }
        std::size_t rem_frames = requested_bytes / sizeof(std::int16_t);
        while (rem_frames > 0 && !self->stop_flag.load(std::memory_order_acquire)) {
            void* dst_void = nullptr;
            std::size_t chunk_bytes = rem_frames * sizeof(std::int16_t);
            if (api.stream_begin_write(s, &dst_void, &chunk_bytes) < 0 || !dst_void || chunk_bytes < 2U) break;
            const std::size_t want_frames = std::min(rem_frames, chunk_bytes / sizeof(std::int16_t));
            auto* dst = static_cast<std::int16_t*>(dst_void);
            const std::size_t got = self->mic_ring.pop(dst, want_frames, false);
            if (got < want_frames) {
                std::memset(dst + got, 0, (want_frames - got) * sizeof(std::int16_t));
            }
            if (api.stream_write(s, dst_void, want_frames * sizeof(std::int16_t), nullptr, 0, pa_seek_relative) < 0) {
                (void)api.stream_cancel_write(s);
                break;
            }
            rem_frames -= want_frames;
        }
    }

    bool start_mic_playback(const std::string& target_sink) {
        if (!pulse.active()) return false;
        const auto& api = pulse_api();
        const std::uint32_t frame_bytes = default_frame_samples * sizeof(std::int16_t);
        const PaSampleSpec spec{pa_sample_s16le, default_sample_rate, 1};
        const PaBufferAttr attr{frame_bytes * 10U, frame_bytes * 3U, frame_bytes, frame_bytes, 0xFFFFFFFFU};
        pulse.lock();
        PaStream* s = api.stream_new(pulse.context(), "XGshell Virtual Mic Feed", &spec, nullptr);
        if (!s) {
            pulse.unlock();
            return false;
        }
        api.stream_set_state_cb(s, &on_stream_state, pulse.mainloop());
        api.stream_set_write_cb(s, &on_mic_play_write, this);
        if (api.stream_connect_playback(s, target_sink.c_str(), &attr, pa_stream_adjust_latency, nullptr, nullptr) < 0 ||
            !wait_stream_ready(pulse, s)) {
            api.stream_set_state_cb(s, nullptr, nullptr);
            api.stream_set_write_cb(s, nullptr, nullptr);
            (void)api.stream_disconnect(s);
            api.stream_unref(s);
            pulse.unlock();
            return false;
        }
        mic_play_stream = s;
        mic_stream_open.store(true, std::memory_order_release);
        pulse.unlock();
        return true;
    }

    bool start_capture(const std::string& monitor) {
        if (!pulse.active()) return false;
        const auto& api = pulse_api();
        cur_lossless = lossless.load(std::memory_order_acquire);
        cur_bitrate = bitrate.load(std::memory_order_acquire);
        const std::uint16_t fs = frame_samples.load(std::memory_order_acquire);
        encoder = std::make_unique<AudioEncoder>(default_sample_rate, 2, cur_lossless, cur_bitrate);
        const std::uint32_t frame_bytes = static_cast<std::uint32_t>(fs) * 2U * sizeof(std::int16_t);
        const PaSampleSpec spec{pa_sample_s16le, default_sample_rate, 2};
        const PaBufferAttr attr{frame_bytes * 6U, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, frame_bytes};
        pulse.lock();
        PaStream* s = api.stream_new(pulse.context(), "XGshell App Capture", &spec, nullptr);
        if (!s) {
            pulse.unlock();
            return false;
        }
        api.stream_set_state_cb(s, &on_stream_state, pulse.mainloop());
        api.stream_set_read_cb(s, &on_capture_read, this);
        if (api.stream_connect_record(s, monitor.c_str(), &attr, pa_stream_adjust_latency) < 0 ||
            !wait_stream_ready(pulse, s)) {
            api.stream_set_state_cb(s, nullptr, nullptr);
            api.stream_set_read_cb(s, nullptr, nullptr);
            (void)api.stream_disconnect(s);
            api.stream_unref(s);
            pulse.unlock();
            return false;
        }
        capture_stream = s;
        pulse.unlock();
        return true;
    }
};

RemoteAudioEngine::RemoteAudioEngine(const std::string& runtime_dir, bool enable_playback, bool enable_mic,
                                     bool lossless, std::function<void()> wake_io)
    : impl_(std::make_unique<Impl>()) {
    impl_->runtime_dir = runtime_dir;
    impl_->want_playback = enable_playback;
    impl_->want_mic = enable_mic;
    impl_->lossless.store(lossless, std::memory_order_release);
    impl_->frame_samples.store(enable_mic ? default_frame_samples : hifi_frame_samples, std::memory_order_release);
    impl_->bitrate.store(enable_mic ? default_stereo_bitrate : hifi_stereo_bitrate, std::memory_order_release);
    impl_->wake_io = std::move(wake_io);
}

RemoteAudioEngine::~RemoteAudioEngine() { stop(); }

bool RemoteAudioEngine::start() {
    if (!impl_ || (!impl_->want_playback && !impl_->want_mic) || !pulse_runtime_available()) return false;
    if (!impl_->pulse.open("xgshell-server")) return false;

    const auto tag = random_hex_tag();
    if (impl_->want_playback) {
        const std::string name = "xgshell_out_" + tag;
        const std::string args = "sink_name=" + name + " rate=48000 channels=2 format=s16le";
        const auto id = impl_->pulse.load_module("module-null-sink", args.c_str());
        if (id != pa_invalid_index) {
            impl_->sink_name = name;
            impl_->sink_module_id = id;
            if (!impl_->start_capture(name + ".monitor")) {
                impl_->pulse.unload_module(id);
                impl_->sink_module_id = pa_invalid_index;
                impl_->sink_name.clear();
            }
        }
    }
    if (impl_->want_mic) {
        // Real-time null-sink + remap-source works on PulseAudio and PipeWire with zero FIFO drops.
        const std::string sink_n = "xgshell_mic_sink_" + tag;
        const std::string sink_args = "sink_name=" + sink_n + " rate=48000 channels=1 format=s16le";
        const auto sid = impl_->pulse.load_module("module-null-sink", sink_args.c_str());
        if (sid != pa_invalid_index) {
            impl_->mic_sink_name = sink_n;
            impl_->mic_sink_module_id = sid;
            const std::string src_n = "xgshell_mic_" + tag;
            const std::string src_args =
                "master=" + sink_n + ".monitor source_name=" + src_n + " rate=48000 channels=1";
            const auto rid = impl_->pulse.load_module("module-remap-source", src_args.c_str());
            if (rid != pa_invalid_index) {
                impl_->source_name = src_n;
                impl_->source_module_id = rid;
            } else {
                impl_->source_name = sink_n + ".monitor";
            }
            if (!impl_->start_mic_playback(sink_n)) {
                if (impl_->source_module_id != pa_invalid_index) {
                    impl_->pulse.unload_module(impl_->source_module_id);
                    impl_->source_module_id = pa_invalid_index;
                }
                impl_->pulse.unload_module(sid);
                impl_->mic_sink_module_id = pa_invalid_index;
                impl_->mic_sink_name.clear();
                impl_->source_name.clear();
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
    return impl_ && impl_->sink_module_id != pa_invalid_index;
}

bool RemoteAudioEngine::active_mic() const noexcept {
    return impl_ && impl_->mic_sink_module_id != pa_invalid_index && impl_->mic_stream_open.load(std::memory_order_acquire);
}

void RemoteAudioEngine::configure(const protocol::ParsedAudioConfig& cfg) {
    if (!impl_ || cfg.stream != 1) return;
    impl_->lossless.store(cfg.mode == 2, std::memory_order_release);
    if (cfg.frame_samples == default_frame_samples || cfg.frame_samples == hifi_frame_samples) {
        impl_->frame_samples.store(cfg.frame_samples, std::memory_order_release);
    }
    if (cfg.bitrate >= 16000U && cfg.bitrate <= 510000U) {
        impl_->bitrate.store(cfg.bitrate, std::memory_order_release);
    }
}

void RemoteAudioEngine::receive_mic(const protocol::ParsedAudioFrame& frame) {
    if (!impl_ || !active_mic() || frame.stream != 2) return;
    if (frame.codec == static_cast<std::uint8_t>(CodecId::Silence)) return;
    if (frame.samples == 0 || frame.samples > hifi_frame_samples) return;
    std::array<std::int16_t, hifi_frame_samples> pcm{};
    if (!impl_->mic_decoder.decode_into(static_cast<CodecId>(frame.codec), frame.payload,
                                        frame.samples, pcm.data(), pcm.size())) {
        return;
    }
    (void)impl_->mic_ring.push(pcm.data(), frame.samples);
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
    impl_->mic_stream_open.store(false, std::memory_order_release);
    impl_->pulse.stop_stream(impl_->capture_stream);
    impl_->pulse.stop_stream(impl_->mic_play_stream);
    if (impl_->sink_module_id != pa_invalid_index) {
        impl_->pulse.unload_module(impl_->sink_module_id);
        impl_->sink_module_id = pa_invalid_index;
    }
    if (impl_->source_module_id != pa_invalid_index) {
        impl_->pulse.unload_module(impl_->source_module_id);
        impl_->source_module_id = pa_invalid_index;
    }
    if (impl_->mic_sink_module_id != pa_invalid_index) {
        impl_->pulse.unload_module(impl_->mic_sink_module_id);
        impl_->mic_sink_module_id = pa_invalid_index;
    }
    impl_->pulse.close();
}

}  // namespace xgshell::audio
