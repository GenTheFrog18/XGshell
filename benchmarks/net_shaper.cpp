#include "net_shaper.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <deque>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace xgshell::bench {
namespace {

using Clock = std::chrono::steady_clock;
using Ms = std::chrono::milliseconds;

constexpr std::uint64_t mbps(std::uint64_t m) noexcept {
    return m * 1'000'000ULL / 8ULL;
}

bool set_nonblocking_nodelay(int fd) noexcept {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) return false;
    const int one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return true;
}

std::uint64_t next_rand(std::uint64_t& state) noexcept {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

struct Chunk {
    Clock::time_point release;
    std::string data;
    std::size_t offset = 0;
};

struct TokenBucket {
    std::uint64_t bytes_per_sec = 0;
    double tokens = 0.0;
    double burst = 65536.0;
    Clock::time_point last = Clock::now();

    void init(std::uint64_t bps, Clock::time_point now) noexcept {
        bytes_per_sec = bps;
        burst = std::max(32768.0, static_cast<double>(bps) * 0.025);
        tokens = burst;
        last = now;
    }

    void refill(Clock::time_point now) noexcept {
        if (bytes_per_sec == 0) return;
        const double sec = std::chrono::duration<double>(now - last).count();
        if (sec > 0.0) {
            tokens = std::min(burst, tokens + sec * static_cast<double>(bytes_per_sec));
            last = now;
        }
    }

    [[nodiscard]] std::size_t allowance() const noexcept {
        if (bytes_per_sec == 0) return 65536;
        return tokens >= 1.0 ? static_cast<std::size_t>(tokens) : 0;
    }

    void consume(std::size_t bytes) noexcept {
        if (bytes_per_sec > 0) tokens = std::max(0.0, tokens - static_cast<double>(bytes));
    }

    [[nodiscard]] int wait_ms() const noexcept {
        if (bytes_per_sec == 0 || tokens >= 1024.0) return 0;
        const double need = std::max(1.0, 1024.0 - tokens);
        return std::max(1, static_cast<int>((need * 1000.0) / static_cast<double>(bytes_per_sec)));
    }
};

struct Conn {
    int client_fd = -1;
    int server_fd = -1;
    std::deque<Chunk> c2s;
    std::deque<Chunk> s2c;
    Clock::time_point last_c2s{};
    Clock::time_point last_s2c{};
    bool client_eof = false;
    bool server_eof = false;
    bool closed = false;

    void close_all() noexcept {
        if (client_fd >= 0) ::close(client_fd);
        if (server_fd >= 0) ::close(server_fd);
        client_fd = server_fd = -1;
        closed = true;
    }
};

int connect_upstream(std::uint16_t port) noexcept {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    const int one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 && errno != EINPROGRESS) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void wake_eventfd(int fd) noexcept {
    if (fd < 0) return;
    const std::uint64_t one = 1;
    const auto written = ::write(fd, &one, sizeof(one));
    (void)written;
}

}  // namespace

NetworkProfile s06_profile(std::string_view code) {
    if (code == "N00") return {"N00", 0, 0, 0, 0, 0, 0};
    if (code == "N01") return {"N01", 20, 0, mbps(30), mbps(30), 0, 0};
    if (code == "N02") return {"N02", 100, 0, mbps(20), mbps(20), 0, 0};
    if (code == "N03") return {"N03", 200, 0, mbps(10), mbps(10), 0, 0};
    if (code == "N04") return {"N04", 400, 0, mbps(5), mbps(5), 0, 0};
    if (code == "N05") return {"N05", 400, 0, mbps(30), mbps(30), 0, 0};
    if (code == "N07") return {"N07", 100, 40, mbps(15), mbps(15), 0, 0};
    if (code == "N09") return {"N09", 100, 0, mbps(20), mbps(20), 1500, 4000};
    if (code == "N10") return {"N10", 100, 0, mbps(20), mbps(20), 0, 0};
    if (code == "N11") return {"N11", 100, 0, mbps(1), mbps(5), 0, 0};
    return {"N00", 0, 0, 0, 0, 0, 0};
}

NetShaper::NetShaper(std::uint16_t upstream_port, NetworkProfile profile)
    : upstream_port_(upstream_port), profile_(std::move(profile)) {}

NetShaper::~NetShaper() { stop(); }

bool NetShaper::start() {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listen_fd_ < 0) return false;
    const int one = 1;
    (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd_, 32) != 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    listen_port_ = ntohs(addr.sin_port);
    wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd_ < 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    stop_ = false;
    worker_ = std::thread([this] { run(); });
    return true;
}

void NetShaper::stop() {
    stop_ = true;
    wake_eventfd(wake_fd_);
    if (worker_.joinable()) worker_.join();
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (wake_fd_ >= 0) {
        ::close(wake_fd_);
        wake_fd_ = -1;
    }
}

void NetShaper::set_blackhole(bool drop_c2s, bool drop_s2c) noexcept {
    drop_c2s_.store(drop_c2s, std::memory_order_release);
    drop_s2c_.store(drop_s2c, std::memory_order_release);
    wake_eventfd(wake_fd_);
}

void NetShaper::trigger_stall(std::uint32_t duration_ms) noexcept {
    pending_stall_ms_.store(duration_ms, std::memory_order_release);
    wake_eventfd(wake_fd_);
}

void NetShaper::run() {
    std::vector<Conn> conns;
    std::uint64_t rng = 0x9e3779b97f4a7c15ULL;
    const auto start_time = Clock::now();
    TokenBucket c2s_bucket;
    TokenBucket s2c_bucket;
    c2s_bucket.init(profile_.c2s_bps, start_time);
    s2c_bucket.init(profile_.s2c_bps, start_time);
    bool auto_stall_fired = profile_.stall_duration_ms == 0;
    Clock::time_point stall_until{};

    const auto next_delay = [&](Clock::time_point now, Clock::time_point& last) {
        const std::uint32_t base = profile_.rtt_ms / 2;
        std::int64_t delta = 0;
        if (profile_.jitter_ms > 0) {
            const auto span = static_cast<std::uint64_t>(profile_.jitter_ms) * 2 + 1;
            delta = static_cast<std::int64_t>(next_rand(rng) % span) - static_cast<std::int64_t>(profile_.jitter_ms);
        }
        const auto ms = std::max<std::int64_t>(0, static_cast<std::int64_t>(base) + delta);
        // Preserve TCP FIFO ordering when jitter varies delay between adjacent chunks.
        const auto target = std::max(last, now + Ms(ms));
        last = target;
        return target;
    };

    while (!stop_.load(std::memory_order_acquire)) {
        const auto now = Clock::now();
        c2s_bucket.refill(now);
        s2c_bucket.refill(now);

        if (const auto req = pending_stall_ms_.exchange(0, std::memory_order_acq_rel); req > 0) {
            stall_until = std::max(stall_until, now + Ms(req));
        }
        if (!auto_stall_fired && !conns.empty() &&
            now >= start_time + Ms(profile_.stall_after_ms)) {
            auto_stall_fired = true;
            stall_until = std::max(stall_until, now + Ms(profile_.stall_duration_ms));
        }
        const bool stalled = now < stall_until;
        const bool drop_c2s = drop_c2s_.load(std::memory_order_acquire);
        const bool drop_s2c = drop_s2c_.load(std::memory_order_acquire);

        int timeout_ms = 20;
        if (stalled) {
            const auto rem = std::chrono::duration_cast<Ms>(stall_until - now).count();
            timeout_ms = static_cast<int>(std::clamp<long long>(rem, 1, 20));
        }

        std::vector<pollfd> fds;
        fds.reserve(2 + conns.size() * 2);
        fds.push_back({listen_fd_, POLLIN, 0});
        fds.push_back({wake_fd_, POLLIN, 0});
        for (const auto& c : conns) {
            short cev = 0;
            short sev = 0;
            if (!drop_c2s && !c.client_eof && c.c2s.size() < 256) cev |= POLLIN;
            if (!drop_s2c && !c.server_eof && c.s2c.size() < 256) sev |= POLLIN;
            if (!stalled && !drop_s2c && !c.s2c.empty() && c.s2c.front().release <= now && s2c_bucket.allowance() > 0) {
                cev |= POLLOUT;
            } else if (!stalled && !drop_s2c && !c.s2c.empty()) {
                const auto wait = c.s2c.front().release > now
                    ? static_cast<int>(std::chrono::duration_cast<Ms>(c.s2c.front().release - now).count())
                    : s2c_bucket.wait_ms();
                timeout_ms = std::min(timeout_ms, std::max(1, wait));
            }
            if (!stalled && !drop_c2s && !c.c2s.empty() && c.c2s.front().release <= now && c2s_bucket.allowance() > 0) {
                sev |= POLLOUT;
            } else if (!stalled && !drop_c2s && !c.c2s.empty()) {
                const auto wait = c.c2s.front().release > now
                    ? static_cast<int>(std::chrono::duration_cast<Ms>(c.c2s.front().release - now).count())
                    : c2s_bucket.wait_ms();
                timeout_ms = std::min(timeout_ms, std::max(1, wait));
            }
            fds.push_back({c.client_fd, cev, 0});
            fds.push_back({c.server_fd, sev, 0});
        }

        const int ready = ::poll(fds.data(), static_cast<nfds_t>(fds.size()), timeout_ms);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) break;

        if (fds[1].revents & POLLIN) {
            std::uint64_t sink = 0;
            while (::read(wake_fd_, &sink, sizeof(sink)) > 0) {}
        }
        if (fds[0].revents & POLLIN) {
            for (;;) {
                const int client = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (client < 0) break;
                set_nonblocking_nodelay(client);
                const int server = connect_upstream(upstream_port_);
                if (server < 0) {
                    ::close(client);
                    continue;
                }
                Conn conn;
                conn.client_fd = client;
                conn.server_fd = server;
                conns.push_back(std::move(conn));
            }
        }

        const auto io_now = Clock::now();
        c2s_bucket.refill(io_now);
        s2c_bucket.refill(io_now);

        for (std::size_t i = 0; i < conns.size() && (2 + i * 2 + 1) < fds.size(); ++i) {
            auto& c = conns[i];
            const auto crev = fds[2 + i * 2].revents;
            const auto srev = fds[2 + i * 2 + 1].revents;

            if ((crev & POLLERR) || (srev & POLLERR)) {
                c.close_all();
                continue;
            }
            if (!drop_c2s && (crev & (POLLIN | POLLHUP))) {
                char buf[16384];
                const auto n = ::recv(c.client_fd, buf, sizeof(buf), MSG_DONTWAIT);
                if (n > 0) {
                    c2s_bytes_.fetch_add(static_cast<std::uint64_t>(n), std::memory_order_relaxed);
                    c.c2s.push_back({next_delay(io_now, c.last_c2s), std::string(buf, static_cast<std::size_t>(n)), 0});
                } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                    c.client_eof = true;
                }
            }
            if (!drop_s2c && (srev & (POLLIN | POLLHUP))) {
                char buf[16384];
                const auto n = ::recv(c.server_fd, buf, sizeof(buf), MSG_DONTWAIT);
                if (n > 0) {
                    s2c_bytes_.fetch_add(static_cast<std::uint64_t>(n), std::memory_order_relaxed);
                    c.s2c.push_back({next_delay(io_now, c.last_s2c), std::string(buf, static_cast<std::size_t>(n)), 0});
                } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                    c.server_eof = true;
                }
            }
            if (!stalled && !drop_c2s && (srev & POLLOUT) && !c.c2s.empty() && c.c2s.front().release <= io_now) {
                auto& front = c.c2s.front();
                const std::size_t avail = std::min(front.data.size() - front.offset, c2s_bucket.allowance());
                if (avail > 0) {
                    const auto n = ::send(c.server_fd, front.data.data() + front.offset, avail, MSG_NOSIGNAL | MSG_DONTWAIT);
                    if (n > 0) {
                        front.offset += static_cast<std::size_t>(n);
                        c2s_bucket.consume(static_cast<std::size_t>(n));
                        if (front.offset == front.data.size()) c.c2s.pop_front();
                    } else if (errno != EAGAIN && errno != EINTR) {
                        c.close_all();
                        continue;
                    }
                }
            }
            if (!stalled && !drop_s2c && (crev & POLLOUT) && !c.s2c.empty() && c.s2c.front().release <= io_now) {
                auto& front = c.s2c.front();
                const std::size_t avail = std::min(front.data.size() - front.offset, s2c_bucket.allowance());
                if (avail > 0) {
                    const auto n = ::send(c.client_fd, front.data.data() + front.offset, avail, MSG_NOSIGNAL | MSG_DONTWAIT);
                    if (n > 0) {
                        front.offset += static_cast<std::size_t>(n);
                        s2c_bucket.consume(static_cast<std::size_t>(n));
                        if (front.offset == front.data.size()) c.s2c.pop_front();
                    } else if (errno != EAGAIN && errno != EINTR) {
                        c.close_all();
                        continue;
                    }
                }
            }
            if (c.client_eof && c.c2s.empty() && !drop_c2s) ::shutdown(c.server_fd, SHUT_WR);
            if (c.server_eof && c.s2c.empty() && !drop_s2c) ::shutdown(c.client_fd, SHUT_WR);
            if (c.client_eof && c.server_eof && c.c2s.empty() && c.s2c.empty()) c.close_all();
        }
        std::erase_if(conns, [](const Conn& c) { return c.closed; });
    }
    for (auto& c : conns) c.close_all();
}

void wake_eventfd(int fd) noexcept {
    if (fd < 0) return;
    const std::uint64_t one = 1;
    const auto written = ::write(fd, &one, sizeof(one));
    (void)written;
}

}  // namespace xgshell::bench
