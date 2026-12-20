#include "net_shaper.hpp"
#include "proc_probe.hpp"
#include "stats.hpp"

#include <arpa/inet.h>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {

using namespace xgshell::bench;
using Clock = std::chrono::steady_clock;

void require(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

void test_stats_and_co() {
    SampleSeries series;
    for (int i = 0; i < 100; ++i) series.record(5.0, 10.0);
    // Single 100 ms stall on a 10 ms open-loop schedule injects 9 omitted samples.
    series.record(100.0, 10.0);
    const auto raw = series.raw_summary();
    const auto co = series.co_summary();
    require(raw.n == 101 && !raw.low_sample_p99, "raw count");
    require(co.n == 110 && co.p95 >= 50.0, "coordinated omission amplifies hidden stall tail");
    require(raw.p95 == 5.0, "raw p95 misses single stall");

    const std::vector<double> flat{100.0, 100.0, 100.0, 100.0};
    require(std::abs(linear_slope(flat)) < 1e-6, "flat slope zero");
    const std::vector<double> leak{100.0, 102.0, 104.0, 106.0};
    require(std::abs(linear_slope(leak) - 2.0) < 1e-6, "linear leak slope exact");

    BenchReport report;
    report.suite = "self-test";
    report.revision = "dev";
    report.environment = host_environment_summary();
    ScenarioResult sc;
    sc.name = "sample";
    sc.profile = "N00";
    sc.raw_latency = raw;
    sc.co_latency = co;
    sc.metrics["ratio"] = 42.5;
    sc.detail = "ok";
    report.scenarios.push_back(sc);
    report.gates.push_back({"G-1", "test", true, 5.0, 10.0, "ms", "pass"});
    const auto json = report.to_json();
    const auto parsed = BenchReport::from_json(json);
    require(parsed.has_value() && parsed->all_passed() &&
            parsed->scenarios.size() == 1 && parsed->gates.size() == 1 &&
            std::abs(parsed->scenarios[0].metrics.at("ratio") - 42.5) < 1e-3,
            "BenchReport JSON round-trip");
}

void test_net_shaper_rtt_and_blackhole() {
    const int srv = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    require(srv >= 0, "create echo socket");
    const int one = 1;
    (void)::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 && ::listen(srv, 4) == 0,
            "listen echo");
    socklen_t len = sizeof(addr);
    require(::getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &len) == 0, "echo port");
    const auto echo_port = ntohs(addr.sin_port);

    std::thread echo([srv] {
        const int c = ::accept(srv, nullptr, nullptr);
        if (c >= 0) {
            char buf[4096];
            for (;;) {
                const auto n = ::recv(c, buf, sizeof(buf), 0);
                if (n <= 0) break;
                if (::send(c, buf, static_cast<std::size_t>(n), MSG_NOSIGNAL) != n) break;
            }
            ::close(c);
        }
        ::close(srv);
    });

    NetworkProfile prof{"test-80ms", 80, 0, 0, 0, 0, 0};
    NetShaper shaper(echo_port, prof);
    require(shaper.start(), "start shaper");

    const int cli = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    require(cli >= 0, "client socket");
    addr.sin_port = htons(shaper.listen_port());
    require(::connect(cli, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "connect shaper");

    const char ping[8] = "XGSH001";
    char pong[8]{};
    const auto t0 = Clock::now();
    require(::send(cli, ping, sizeof(ping), MSG_NOSIGNAL) == sizeof(ping), "send ping");
    require(::recv(cli, pong, sizeof(pong), MSG_WAITALL) == sizeof(pong), "recv pong");
    const auto rtt_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    require(std::memcmp(ping, pong, sizeof(ping)) == 0, "echo bytes exact");
    require(rtt_ms >= 65.0 && rtt_ms <= 250.0, "shaper enforced ~80ms RTT");
    require(shaper.c2s_bytes() == sizeof(ping) && shaper.s2c_bytes() == sizeof(pong), "wire byte counters");

    shaper.set_blackhole(false, true);
    timeval tv{0, 150000};
    (void)::setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    require(::send(cli, ping, sizeof(ping), MSG_NOSIGNAL) == sizeof(ping), "send during blackhole");
    require(::recv(cli, pong, sizeof(pong), 0) < 0, "s2c blackhole dropped reply");

    ::close(cli);
    shaper.stop();
    echo.join();
}

void test_proc_probe() {
    ProcTreeProbe probe({::getpid()});
    const auto s = probe.sample_now();
    require(s.process_count >= 1 && s.rss_kib > 0, "probe measured self process");
    require(verify_no_leaks({}, {}, {}).empty(), "empty leak check clean");
}

}  // namespace

int main() {
    try {
        test_stats_and_co();
        test_net_shaper_rtt_and_blackhole();
        test_proc_probe();
        std::cout << "Benchmark core self-tests passed\n";
    } catch (const std::exception& err) {
        std::cerr << err.what() << '\n';
        return 1;
    }
}
