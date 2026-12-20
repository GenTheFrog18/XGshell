#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>

namespace xgshell::bench {

struct NetworkProfile {
    std::string name;
    std::uint32_t rtt_ms = 0;
    std::uint32_t jitter_ms = 0;
    std::uint64_t c2s_bps = 0;
    std::uint64_t s2c_bps = 0;
    std::uint32_t stall_after_ms = 0;
    std::uint32_t stall_duration_ms = 0;
};

[[nodiscard]] NetworkProfile s06_profile(std::string_view code);

class NetShaper {
public:
    NetShaper(std::uint16_t upstream_port, NetworkProfile profile);
    ~NetShaper();
    NetShaper(const NetShaper&) = delete;
    NetShaper& operator=(const NetShaper&) = delete;

    [[nodiscard]] bool start();
    void stop();
    [[nodiscard]] std::uint16_t listen_port() const noexcept { return listen_port_; }
    [[nodiscard]] std::uint64_t c2s_bytes() const noexcept { return c2s_bytes_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t s2c_bytes() const noexcept { return s2c_bytes_.load(std::memory_order_relaxed); }
    void reset_counters() noexcept {
        c2s_bytes_.store(0, std::memory_order_relaxed);
        s2c_bytes_.store(0, std::memory_order_relaxed);
    }
    void set_blackhole(bool drop_c2s, bool drop_s2c) noexcept;
    void trigger_stall(std::uint32_t duration_ms) noexcept;

private:
    void run();

    std::uint16_t upstream_port_ = 0;
    std::uint16_t listen_port_ = 0;
    NetworkProfile profile_;
    int listen_fd_ = -1;
    int wake_fd_ = -1;
    std::atomic<bool> stop_{false};
    std::atomic<bool> drop_c2s_{false};
    std::atomic<bool> drop_s2c_{false};
    std::atomic<std::uint64_t> c2s_bytes_{0};
    std::atomic<std::uint64_t> s2c_bytes_{0};
    std::atomic<std::uint32_t> pending_stall_ms_{0};
    std::thread worker_;
};

}  // namespace xgshell::bench
