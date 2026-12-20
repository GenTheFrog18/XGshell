#include "net_shaper.hpp"
#include "proc_probe.hpp"
#include "stats.hpp"

#include "xgshell/s01/session_supervisor.hpp"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>
#undef None
#undef Status

#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <poll.h>
#include <pwd.h>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using namespace xgshell::bench;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

void check(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error(msg);
}

std::string run_capture(const std::vector<std::string>& argv, int& exit_code, int timeout_ms = 30000) {
    int pipefd[2]{-1, -1};
    check(::pipe(pipefd) == 0, "pipe failed");
    const pid_t pid = ::fork();
    check(pid >= 0, "fork failed");
    if (pid == 0) {
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[1]);
        std::vector<char*> cargv;
        cargv.reserve(argv.size() + 1);
        for (const auto& s : argv) cargv.push_back(const_cast<char*>(s.c_str()));
        cargv.push_back(nullptr);
        ::execvp(cargv[0], cargv.data());
        ::_exit(127);
    }
    ::close(pipefd[1]);
    std::string out;
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (rem <= 0) {
            ::kill(pid, SIGKILL);
            break;
        }
        pollfd pfd{pipefd[0], POLLIN, 0};
        const int r = ::poll(&pfd, 1, static_cast<int>(std::min<long long>(rem, 100)));
        if (r > 0) {
            char buf[4096];
            const auto n = ::read(pipefd[0], buf, sizeof(buf));
            if (n > 0) out.append(buf, static_cast<std::size_t>(n));
            else if (n == 0) break;
        }
    }
    ::close(pipefd[0]);
    int status = 0;
    (void)::waitpid(pid, &status, 0);
    exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
    return out;
}

std::uint16_t free_tcp_port() {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    check(fd >= 0, "socket for free port");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "bind ephemeral port");
    socklen_t len = sizeof(addr);
    check(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0, "getsockname port");
    const auto port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

unsigned long encode_seq_pixel(std::uint32_t seq) noexcept {
    const unsigned long r = seq & 0xFFUL;
    const unsigned long g = (seq >> 8) & 0xFFUL;
    const unsigned long b = 0x80UL | ((seq >> 16) & 0x7FUL);
    return (r << 16) | (g << 8) | b;
}

std::optional<std::uint32_t> decode_seq_pixel(unsigned long pixel) noexcept {
    const unsigned long b = pixel & 0xFFUL;
    if ((b & 0x80UL) == 0) return std::nullopt;
    const unsigned long r = (pixel >> 16) & 0xFFUL;
    const unsigned long g = (pixel >> 8) & 0xFFUL;
    return static_cast<std::uint32_t>(r | (g << 8) | ((b & 0x7FUL) << 16));
}

bool dump_window_rgb(Display* disp, Window win, unsigned w, unsigned h, const fs::path& dst) {
    XSync(disp, False);
    auto* img = XGetImage(disp, win, 0, 0, w, h, AllPlanes, ZPixmap);
    if (!img) return false;
    const auto tmp = dst.string() + ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    std::string row(static_cast<std::size_t>(w) * 3, '\0');
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            const auto px = XGetPixel(img, static_cast<int>(x), static_cast<int>(y));
            row[x * 3] = static_cast<char>((px >> 16) & 0xFF);
            row[x * 3 + 1] = static_cast<char>((px >> 8) & 0xFF);
            row[x * 3 + 2] = static_cast<char>(px & 0xFF);
        }
        out.write(row.data(), static_cast<std::streamsize>(row.size()));
    }
    XDestroyImage(img);
    out.close();
    if (!out) return false;
    fs::rename(tmp, dst);
    return true;
}

int run_fixture(const std::string& mode, const fs::path& ctrl_dir, unsigned w, unsigned h, const std::string& title) {
    Display* disp = XOpenDisplay(nullptr);
    if (!disp) return 2;
    const Window root = DefaultRootWindow(disp);
    Window win = XCreateSimpleWindow(disp, root, 0, 0, w, h, 0, 0, 0x182230);
    XStoreName(disp, win, title.c_str());
    const Atom wm_proto = XInternAtom(disp, "WM_PROTOCOLS", False);
    Atom wm_del = XInternAtom(disp, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(disp, win, &wm_del, 1);
    if (mode == "borderless") {
        const Atom motif = XInternAtom(disp, "_MOTIF_WM_HINTS", False);
        const unsigned long hints[5] = {2UL, 0UL, 0UL, 0UL, 0UL};
        XChangeProperty(disp, win, motif, motif, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(hints), 5);
    }
    XSelectInput(disp, win, ExposureMask | KeyPressMask | KeyReleaseMask | ButtonPressMask |
                            ButtonReleaseMask | StructureNotifyMask);
    XMapWindow(disp, win);
    const GC gc = XCreateGC(disp, win, 0, nullptr);

    // Paint initial distinctive pattern so startup convergence is verifiable.
    const auto paint_base = [&](unsigned cw, unsigned ch) {
        XSetForeground(disp, gc, 0x182230);
        XFillRectangle(disp, win, gc, 0, 0, cw, ch);
        XSetForeground(disp, gc, 0x305580);
        XFillRectangle(disp, win, gc, 0, 0, std::min(cw, 64U), std::min(ch, 64U));
        XSetForeground(disp, gc, 0x709020);
        if (cw > 64 && ch > 64) XFillRectangle(disp, win, gc, static_cast<int>(cw - 64), static_cast<int>(ch - 64), 64, 64);
        XFlush(disp);
    };
    paint_base(w, h);
    (void)write_text_file((ctrl_dir / "pid").string(), std::to_string(::getpid()));

    std::uint32_t seq = 0;
    unsigned cur_w = w;
    unsigned cur_h = h;
    bool running = true;
    std::mt19937_64 rng(20261220ULL);
    auto last_auto = Clock::now();
    unsigned step = 0;

    while (running) {
        while (XPending(disp) > 0) {
            XEvent ev{};
            XNextEvent(disp, &ev);
            if (ev.type == ClientMessage && ev.xclient.message_type == wm_proto &&
                static_cast<Atom>(ev.xclient.data.l[0]) == wm_del) {
                running = false;
            } else if (ev.type == ConfigureNotify && ev.xconfigure.window == win) {
                cur_w = static_cast<unsigned>(std::max(1, ev.xconfigure.width));
                cur_h = static_cast<unsigned>(std::max(1, ev.xconfigure.height));
            } else if (ev.type == KeyPress) {
                ++seq;
                XSetForeground(disp, gc, encode_seq_pixel(seq));
                XFillRectangle(disp, win, gc, 16, 16, 32, 32);
                XSetForeground(disp, gc, 0x203040 + (seq * 17 % 0x800000));
                if (cur_w > 120 && cur_h > 120) {
                    XFillRectangle(disp, win, gc, static_cast<int>(cur_w - 110), static_cast<int>(cur_h - 110), 100, 100);
                }
                XFlush(disp);
            }
        }

        if (fs::exists(ctrl_dir / "cmd_sparse")) {
            fs::remove(ctrl_dir / "cmd_sparse");
            for (unsigned i = 0; i < 60; ++i) {
                XSetForeground(disp, gc, 0x104080 + i * 7);
                XFillRectangle(disp, win, gc, 0, 0, 100, 100);
                XSetForeground(disp, gc, 0x804010 + i * 11);
                XFillRectangle(disp, win, gc, static_cast<int>(cur_w - 100), static_cast<int>(cur_h - 100), 100, 100);
                XFlush(disp);
                std::this_thread::sleep_for(8ms);
            }
            (void)write_text_file((ctrl_dir / "done_sparse").string(), "1");
        }
        if (fs::exists(ctrl_dir / "cmd_noise")) {
            fs::remove(ctrl_dir / "cmd_noise");
            auto* img = XGetImage(disp, win, 0, 0, cur_w, cur_h, AllPlanes, ZPixmap);
            if (img) {
                for (unsigned y = 0; y < cur_h; ++y) {
                    for (unsigned x = 0; x < cur_w; ++x) {
                        XPutPixel(img, static_cast<int>(x), static_cast<int>(y),
                                  static_cast<unsigned long>(rng() & 0xFFFFFFUL));
                    }
                }
                XPutImage(disp, win, gc, img, 0, 0, 0, 0, cur_w, cur_h);
                XDestroyImage(img);
                XSync(disp, False);
            }
            (void)write_text_file((ctrl_dir / "done_noise").string(), "1");
        }
        if (fs::exists(ctrl_dir / "cmd_resize_storm")) {
            fs::remove(ctrl_dir / "cmd_resize_storm");
            for (unsigned i = 0; i < 12; ++i) {
                const unsigned nw = 640 + (i % 5) * 96;
                const unsigned nh = 400 + (i % 4) * 80;
                XResizeWindow(disp, win, nw, nh);
                XFlush(disp);
                std::this_thread::sleep_for(45ms);
                paint_base(nw, nh);
                cur_w = nw;
                cur_h = nh;
            }
            (void)write_text_file((ctrl_dir / "done_resize_storm").string(),
                                  std::to_string(cur_w) + "x" + std::to_string(cur_h));
        }
        if (fs::exists(ctrl_dir / "cmd_churn")) {
            fs::remove(ctrl_dir / "cmd_churn");
            for (int i = 0; i < 50; ++i) {
                Window child = XCreateSimpleWindow(disp, root, 40 + (i % 8) * 20, 40 + (i % 6) * 20, 120, 80, 0, 0, 0x552244);
                XSetTransientForHint(disp, child, win);
                XMapWindow(disp, child);
                XFlush(disp);
                std::this_thread::sleep_for(6ms);
                XDestroyWindow(disp, child);
                XFlush(disp);
            }
            paint_base(cur_w, cur_h);
            (void)write_text_file((ctrl_dir / "done_churn").string(), "50");
        }
        if (fs::exists(ctrl_dir / "cmd_stuck_key")) {
            fs::remove(ctrl_dir / "cmd_stuck_key");
            XUnmapWindow(disp, win);
            XFlush(disp);
            std::this_thread::sleep_for(120ms);
            char keys[32]{};
            XQueryKeymap(disp, keys);
            int pressed = 0;
            for (char b : keys) {
                for (int bit = 0; bit < 8; ++bit) {
                    if (b & (1 << bit)) ++pressed;
                }
            }
            XMapWindow(disp, win);
            XFlush(disp);
            paint_base(cur_w, cur_h);
            (void)write_text_file((ctrl_dir / "done_stuck_key").string(), std::to_string(pressed));
        }
        if (fs::exists(ctrl_dir / "cmd_soak")) {
            fs::remove(ctrl_dir / "cmd_soak");
            for (unsigned i = 0; i < 1500; ++i) {
                XSetForeground(disp, gc, 0x201050 + ((i * 31) % 0xC00000));
                XFillRectangle(disp, win, gc, static_cast<int>((i * 19) % std::max(1U, cur_w - 64)),
                               static_cast<int>((i * 13) % std::max(1U, cur_h - 64)), 64, 64);
                XFlush(disp);
                std::this_thread::sleep_for(3ms);
            }
            (void)write_text_file((ctrl_dir / "done_soak").string(), "1500");
        }
        if (mode == "noisy" && Clock::now() - last_auto >= 16ms) {
            last_auto = Clock::now();
            ++step;
            XSetForeground(disp, gc, 0x331100 + ((step * 23) % 0xAA0000));
            XFillRectangle(disp, win, gc, static_cast<int>((step * 37) % std::max(1U, cur_w - 200)),
                           static_cast<int>((step * 29) % std::max(1U, cur_h - 200)), 200, 200);
            XFlush(disp);
        }
        if (fs::exists(ctrl_dir / "cmd_token")) {
            const auto tok_text = read_text_file((ctrl_dir / "cmd_token").string()).value_or("1");
            fs::remove(ctrl_dir / "cmd_token");
            const auto tok = static_cast<std::uint32_t>(std::strtoul(tok_text.c_str(), nullptr, 10));
            XSetForeground(disp, gc, encode_seq_pixel(tok));
            XFillRectangle(disp, win, gc, 16, 16, 48, 48);
            XFlush(disp);
        }
        if (fs::exists(ctrl_dir / "cmd_dump")) {
            fs::remove(ctrl_dir / "cmd_dump");
            (void)dump_window_rgb(disp, win, cur_w, cur_h, ctrl_dir / "ref.rgb");
        }
        if (fs::exists(ctrl_dir / "cmd_quit")) {
            fs::remove(ctrl_dir / "cmd_quit");
            running = false;
        }
        pollfd pfd{ConnectionNumber(disp), POLLIN, 0};
        (void)::poll(&pfd, 1, 2);
    }

    XFreeGC(disp, gc);
    XDestroyWindow(disp, win);
    XCloseDisplay(disp);
    return 0;
}

struct LoopbackSshd {
    fs::path dir;
    pid_t pid = -1;
    std::uint16_t port = 0;
    fs::path user_key;
    fs::path known_hosts;
    fs::path user_ssh_config;
    std::string orig_ssh_config;
    bool had_ssh_config = false;
    mutable bool modified_ssh_config = false;

    static fs::path real_home_dir() {
        std::array<char, 16384> buf{};
        passwd entry{};
        passwd* res = nullptr;
        if (::getpwuid_r(::getuid(), &entry, buf.data(), buf.size(), &res) == 0 && res && entry.pw_dir) {
            return fs::path(entry.pw_dir);
        }
        return fs::path(std::getenv("HOME") ? std::getenv("HOME") : "/tmp");
    }

    static std::string strip_bench_block(const std::string& content) {
        const std::string begin_tag = "\n# BEGIN XGSHELL_BENCH_TMP\n";
        const std::string end_tag = "# END XGSHELL_BENCH_TMP\n";
        auto b = content.find(begin_tag);
        if (b == std::string::npos) {
            const std::string alt_begin = "# BEGIN XGSHELL_BENCH_TMP\n";
            b = content.find(alt_begin);
            if (b == std::string::npos) return content;
        }
        const auto e = content.find(end_tag, b);
        if (e == std::string::npos) return content.substr(0, b);
        return content.substr(0, b) + content.substr(e + end_tag.size());
    }

    static void atomic_write_0600(const fs::path& dst, std::string_view data) {
        const auto tmp = dst.string() + ".xgshell-bench.tmp." + std::to_string(::getpid());
        check(write_text_file(tmp, data), "write temp ssh config");
        ::chmod(tmp.c_str(), 0600);
        check(::rename(tmp.c_str(), dst.c_str()) == 0, "rename temp ssh config");
    }

    void start(const std::string& server_bin) {
        auto pat = (fs::temp_directory_path() / "xgshell-bench-sshd.XXXXXX").string();
        check(::mkdtemp(pat.data()) != nullptr, "mkdtemp sshd");
        dir = pat;
        ::chmod(dir.c_str(), 0700);
        const auto host_key = dir / "host_ed25519";
        user_key = dir / "user_ed25519";
        int rc = 0;
        (void)run_capture({"ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", host_key.string()}, rc);
        check(rc == 0, "ssh-keygen host");
        (void)run_capture({"ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", user_key.string()}, rc);
        check(rc == 0, "ssh-keygen user");
        port = free_tcp_port();

        const auto upub = read_text_file(user_key.string() + ".pub");
        const auto hpub = read_text_file(host_key.string() + ".pub");
        check(upub && hpub, "read pubkeys");
        std::string pub_line = *upub;
        while (!pub_line.empty() && (pub_line.back() == '\n' || pub_line.back() == '\r')) pub_line.pop_back();
        const auto auth_keys = dir / "authorized_keys";
        const bool has_dbus = ::access("/usr/bin/dbus-run-session", X_OK) == 0;
        const std::string cmd = has_dbus
            ? "/usr/bin/dbus-run-session -- " + server_bin + " --stdio-v1"
            : server_bin + " --stdio-v1";
        check(write_text_file(auth_keys.string(), "command=\"" + cmd + "\",restrict " + pub_line + "\n"),
              "write authorized_keys");
        ::chmod(auth_keys.c_str(), 0600);

        std::istringstream hss(*hpub);
        std::string htype;
        std::string hdata;
        hss >> htype >> hdata;
        known_hosts = dir / "known_hosts";
        const std::string user = std::getenv("USER") ? std::getenv("USER") : "user";
        const auto cfg = dir / "sshd_config";
        std::ostringstream scfg;
        scfg << "Port " << port << "\n"
             << "ListenAddress 127.0.0.1\n"
             << "HostKey " << host_key.string() << "\n"
             << "AuthorizedKeysFile " << auth_keys.string() << "\n"
             << "PasswordAuthentication no\n"
             << "KbdInteractiveAuthentication no\n"
             << "PubkeyAuthentication yes\n"
             << "PidFile " << (dir / "sshd.pid").string() << "\n"
             << "UsePAM no\nStrictModes no\nAllowUsers " << user << "\n";
        check(write_text_file(cfg.string(), scfg.str()), "write sshd_config");

        const auto ssh_dir = real_home_dir() / ".ssh";
        fs::create_directories(ssh_dir);
        ::chmod(ssh_dir.c_str(), 0700);
        user_ssh_config = ssh_dir / "config";
        if (fs::exists(user_ssh_config)) {
            had_ssh_config = true;
            orig_ssh_config = strip_bench_block(read_text_file(user_ssh_config.string()).value_or(""));
        }

        const char* sshd_path = ::access("/usr/sbin/sshd", X_OK) == 0 ? "/usr/sbin/sshd" : "/usr/bin/sshd";
        pid = ::fork();
        check(pid >= 0, "fork sshd");
        if (pid == 0) {
            ::execl(sshd_path, sshd_path, "-D", "-e", "-f", cfg.c_str(), nullptr);
            ::_exit(127);
        }
        std::this_thread::sleep_for(350ms);
        check(::kill(pid, 0) == 0, "sshd failed to start");
        host_key_line_ = htype + " " + hdata;
    }

    void write_client_ssh_config(const fs::path&, std::uint16_t target_port) const {
        check(write_text_file(known_hosts.string(),
                              "[127.0.0.1]:" + std::to_string(target_port) + " " + host_key_line_ + "\n"),
              "write client known_hosts");
        ::chmod(known_hosts.c_str(), 0600);
        const std::string user = std::getenv("USER") ? std::getenv("USER") : "user";
        std::ostringstream cfg;
        cfg << orig_ssh_config;
        if (!orig_ssh_config.empty() && orig_ssh_config.back() != '\n') cfg << '\n';
        cfg << "\n# BEGIN XGSHELL_BENCH_TMP\n"
            << "Host xgshell-bench-loopback\n"
            << "  HostName 127.0.0.1\n"
            << "  Port " << target_port << "\n"
            << "  User " << user << "\n"
            << "  IdentityFile " << user_key.string() << "\n"
            << "  IdentitiesOnly yes\n"
            << "  UserKnownHostsFile " << known_hosts.string() << "\n"
            << "  GlobalKnownHostsFile /dev/null\n"
            << "  StrictHostKeyChecking yes\n"
            << "  BatchMode yes\n"
            << "  Compression no\n"
            << "# END XGSHELL_BENCH_TMP\n";
        atomic_write_0600(user_ssh_config, cfg.str());
        modified_ssh_config = true;
    }

    ~LoopbackSshd() {
        if (modified_ssh_config && !user_ssh_config.empty()) {
            try {
                if (had_ssh_config) atomic_write_0600(user_ssh_config, orig_ssh_config);
                else { std::error_code ec; fs::remove(user_ssh_config, ec); }
            } catch (...) {}
        }
        if (pid > 0) {
            ::kill(pid, SIGTERM);
            int st = 0;
            (void)::waitpid(pid, &st, 0);
        }
        std::error_code ec;
        if (!dir.empty()) fs::remove_all(dir, ec);
    }

private:
    std::string host_key_line_;
};

Window find_window_by_title(Display* disp, Window root, std::string_view wanted) {
    Window r = 0, p = 0;
    Window* children = nullptr;
    unsigned count = 0;
    if (!XQueryTree(disp, root, &r, &p, &children, &count)) return 0;
    Window found = 0;
    for (unsigned i = 0; i < count && !found; ++i) {
        char* name = nullptr;
        if (XFetchName(disp, children[i], &name) && name) {
            const bool match = std::string_view(name) == wanted;
            XFree(name);
            if (match) {
                XWindowAttributes a{};
                if (XGetWindowAttributes(disp, children[i], &a) && a.map_state == IsViewable) {
                    found = children[i];
                }
            }
        }
        if (!found) found = find_window_by_title(disp, children[i], wanted);
    }
    if (children) XFree(children);
    return found;
}

bool compare_local_pixels_exact(Display* disp, Window win, const fs::path& ref_path,
                                unsigned w, unsigned h, std::string& mismatch_out) {
    const auto ref = read_text_file(ref_path.string());
    if (!ref || ref->size() != static_cast<std::size_t>(w) * h * 3) {
        mismatch_out = "reference image missing or wrong size";
        return false;
    }
    XSync(disp, False);
    XWindowAttributes attrs{};
    if (!XGetWindowAttributes(disp, win, &attrs) || static_cast<unsigned>(attrs.width) < w ||
        static_cast<unsigned>(attrs.height) < h) {
        mismatch_out = "local window dimensions mismatch";
        return false;
    }
    auto* img = XGetImage(disp, win, 0, 0, w, h, AllPlanes, ZPixmap);
    if (!img) {
        mismatch_out = "local XGetImage failed";
        return false;
    }
    bool ok = true;
    for (unsigned y = 0; y < h && ok; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            const auto px = XGetPixel(img, static_cast<int>(x), static_cast<int>(y));
            const auto idx = (static_cast<std::size_t>(y) * w + x) * 3;
            const auto er = static_cast<unsigned char>((*ref)[idx]);
            const auto eg = static_cast<unsigned char>((*ref)[idx + 1]);
            const auto eb = static_cast<unsigned char>((*ref)[idx + 2]);
            const auto ar = static_cast<unsigned char>((px >> 16) & 0xFF);
            const auto ag = static_cast<unsigned char>((px >> 8) & 0xFF);
            const auto ab = static_cast<unsigned char>(px & 0xFF);
            if (ar != er || ag != eg || ab != eb) {
                mismatch_out = "pixel mismatch at (" + std::to_string(x) + "," + std::to_string(y) + ")";
                ok = false;
                break;
            }
        }
    }
    XDestroyImage(img);
    return ok;
}

double extract_json_metric(std::string_view json, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\":";
    const auto pos = json.find(needle);
    if (pos == std::string_view::npos) return -1.0;
    auto rest = json.substr(pos + needle.size());
    while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
    double val = -1.0;
    const auto end = rest.find_first_of(",}");
    const auto tok = rest.substr(0, end);
    if (tok == "null") return -1.0;
    (void)std::from_chars(tok.data(), tok.data() + tok.size(), val);
    return val;
}

double extract_timer_field(std::string_view json, std::string_view timer, std::string_view field) {
    const std::string needle = "\"" + std::string(timer) + "\":{";
    const auto pos = json.find(needle);
    if (pos == std::string_view::npos) return -1.0;
    const auto end = json.find('}', pos);
    if (end == std::string_view::npos) return -1.0;
    return extract_json_metric(json.substr(pos, end - pos + 1), field);
}

struct LiveSession {
    fs::path root;
    fs::path ctrl;
    std::string session_id;
    std::string title;
    std::string display_num;
    std::unique_ptr<xgshell::s01::SessionSupervisor> local_sup;
    Display* local_disp = nullptr;
    Window local_win = 0;

    bool launch(const std::string& self_bin, const std::string& client_bin,
                const LoopbackSshd& sshd, std::uint16_t shaper_port,
                const std::string& fixture_mode, unsigned w, unsigned h,
                unsigned geom_w, unsigned geom_h, const std::string& win_title,
                int startup_sec = 45) {
        title = win_title;
        auto pat = (fs::temp_directory_path() / "xgshell-bench-ses.XXXXXX").string();
        if (!::mkdtemp(pat.data())) return false;
        root = pat;
        ::chmod(root.c_str(), 0700);
        ctrl = root / "ctrl";
        fs::create_directories(ctrl);
        ::chmod(ctrl.c_str(), 0700);
        sshd.write_client_ssh_config(root, shaper_port);

        xgshell::s01::SessionResources res;
        res.runtime_directory = (root / "xgshell-display").string();
        res.xauthority = res.runtime_directory + "/authority";
        res.wm_config = res.runtime_directory + "/openbox.xml";
        res.private_wm_config = true;
        local_sup = std::make_unique<xgshell::s01::SessionSupervisor>(res);
        std::string sup_err;
        if (!local_sup->start_xvfb(geom_w + 128, geom_h + 128, 24, &sup_err) ||
            !local_sup->wait_for_x_ready(4000, &sup_err) ||
            !local_sup->start_openbox(&sup_err) ||
            !local_sup->wait_for_wm_ready(4000, &sup_err)) {
            std::cerr << "local Xvfb/Openbox failed: " << sup_err << '\n';
            return false;
        }
        display_num = local_sup->resources().display.substr(1);
        ::setenv("HOME", root.c_str(), 1);
        ::setenv("XDG_RUNTIME_DIR", root.c_str(), 1);
        ::setenv("XDG_CACHE_HOME", root.c_str(), 1);
        ::setenv("DISPLAY", local_sup->resources().display.c_str(), 1);
        ::setenv("XAUTHORITY", local_sup->resources().xauthority.c_str(), 1);

        int rc = 0;
        const auto geom = std::to_string(geom_w) + "x" + std::to_string(geom_h);
        const auto out = run_capture({
            client_bin, "--detach", "--geometry", geom,
            "--startup-timeout", std::to_string(startup_sec),
            "--exec-path", self_bin, "xgshell-bench-loopback", "--",
            "--fixture", fixture_mode, ctrl.string(),
            std::to_string(w), std::to_string(h), title
        }, rc, (startup_sec + 10) * 1000);
        if (rc != 0) {
            std::cerr << "launch failed (" << rc << "): " << out << '\n';
            return false;
        }
        // Extract 32-hex session ID from output.
        std::istringstream iss(out);
        std::string tok;
        while (iss >> tok) {
            if (tok.size() == 32 && std::all_of(tok.begin(), tok.end(), [](char c) {
                    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                })) {
                session_id = tok;
            }
        }
        if (session_id.empty()) return false;

        local_disp = XOpenDisplay(local_sup->resources().display.c_str());
        if (!local_disp) return false;
        const auto until = Clock::now() + 8s;
        while (Clock::now() < until && !local_win) {
            local_win = find_window_by_title(local_disp, DefaultRootWindow(local_disp), title);
            if (!local_win) std::this_thread::sleep_for(15ms);
        }
        return local_win != 0;
    }

    std::string stats_json(const std::string& client_bin) const {
        ::setenv("XDG_RUNTIME_DIR", root.c_str(), 1);
        int rc = 0;
        return run_capture({client_bin, "stats", session_id, "--jsonl", "--once"}, rc, 5000);
    }

    bool verify_pixels_exact(unsigned w, unsigned h, std::string& err, int timeout_ms = 8000) const {
        fs::remove(ctrl / "ref.rgb");
        (void)write_text_file((ctrl / "cmd_dump").string(), "1");
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!fs::exists(ctrl / "ref.rgb") && Clock::now() < deadline) {
            std::this_thread::sleep_for(10ms);
        }
        if (!fs::exists(ctrl / "ref.rgb")) {
            err = "remote fixture did not write reference image";
            return false;
        }
        while (Clock::now() < deadline) {
            if (compare_local_pixels_exact(local_disp, local_win, ctrl / "ref.rgb", w, h, err)) return true;
            std::this_thread::sleep_for(20ms);
        }
        return false;
    }

    std::string shutdown_and_check_leaks() {
        (void)write_text_file((ctrl / "cmd_quit").string(), "1");
        std::this_thread::sleep_for(400ms);
        if (local_disp) {
            XCloseDisplay(local_disp);
            local_disp = nullptr;
        }
        if (local_sup) {
            (void)local_sup->stop_ordered(1000, 1000);
            (void)local_sup->cleanup_owned_files();
            local_sup.reset();
        }
        std::error_code ec;
        fs::remove_all(root, ec);
        return verify_no_leaks({}, display_num.empty() ? std::vector<std::string>{} : std::vector<std::string>{display_num},
                               {root});
    }

    ~LiveSession() {
        if (local_disp) XCloseDisplay(local_disp);
        if (local_sup) {
            (void)local_sup->stop_ordered(500, 500);
            (void)local_sup->cleanup_owned_files();
        }
        std::error_code ec;
        if (!root.empty()) fs::remove_all(root, ec);
    }
};

struct BenchConfig {
    std::string self_bin;
    std::string client_bin;
    std::string server_bin;
    std::string out_dir;
    std::string revision = "goyshell";
    std::string filter;
    int open_loop_tokens = 200;
    int repeats = 3;
};

bool want_scenario(const BenchConfig& cfg, std::string_view name) {
    return cfg.filter.empty() || name.find(cfg.filter) != std::string_view::npos;
}

void run_e1_idle(const BenchConfig& cfg, const LoopbackSshd& sshd, BenchReport& report) {
    if (!want_scenario(cfg, "E1_idle")) return;
    NetShaper shaper(sshd.port, s06_profile("N00"));
    check(shaper.start(), "start E1 shaper");
    LiveSession ses;
    check(ses.launch(cfg.self_bin, cfg.client_bin, sshd, shaper.listen_port(),
                     "normal", 1024, 768, 1280, 900, "XGSBench-E1"), "launch E1");
    std::this_thread::sleep_for(1s);
    const auto before_json = ses.stats_json(cfg.client_bin);
    const double f0 = extract_json_metric(before_json, "full") + extract_json_metric(before_json, "region");
    shaper.reset_counters();
    ProcTreeProbe probe({::getpid()});
    (void)probe.sample_now();
    for (int i = 0; i < 150; ++i) {
        std::this_thread::sleep_for(100ms);
        (void)probe.sample_now();
    }
    const auto after_json = ses.stats_json(cfg.client_bin);
    const double f1 = extract_json_metric(after_json, "full") + extract_json_metric(after_json, "region");
    const auto idle_bytes = shaper.s2c_bytes() + shaper.c2s_bytes();
    const double idle_frames = std::max(0.0, f1 - f0);
    std::string pix_err;
    const bool exact = ses.verify_pixels_exact(1024, 768, pix_err);
    const auto leaks = ses.shutdown_and_check_leaks();
    shaper.stop();

    const bool pass = exact && leaks.empty() && idle_frames == 0.0 && idle_bytes < 4096;
    ScenarioResult sc;
    sc.name = "E1_idle_overhead";
    sc.profile = "N00";
    sc.passed = pass;
    sc.metrics["idle_frames"] = idle_frames;
    sc.metrics["wire_s2c_bytes"] = static_cast<double>(idle_bytes);
    sc.detail = exact && leaks.empty() ? "15s idle clean" : (pix_err + " " + leaks);
    report.scenarios.push_back(sc);
    report.gates.push_back({"PERF-10", "Idle 15s spurious frames & wire bytes", pass,
                            static_cast<double>(idle_bytes), 4096.0, "B",
                            "frames=" + std::to_string(static_cast<int>(idle_frames))});
}

void run_e2_sparse_disjoint(const BenchConfig& cfg, const LoopbackSshd& sshd, BenchReport& report) {
    for (const char* prof_code : {"N00", "N02", "N04"}) {
        const std::string sname = std::string("E2_sparse_disjoint_") + prof_code;
        if (!want_scenario(cfg, sname)) continue;
        NetShaper shaper(sshd.port, s06_profile(prof_code));
        check(shaper.start(), "start E2 shaper");
        LiveSession ses;
        check(ses.launch(cfg.self_bin, cfg.client_bin, sshd, shaper.listen_port(),
                         "borderless", 1920, 1080, 1920, 1080, "XGSBench-E2"), "launch E2");
        std::this_thread::sleep_for(300ms);
        shaper.reset_counters();
        (void)write_text_file((ses.ctrl / "cmd_sparse").string(), "1");
        const auto until = Clock::now() + 20s;
        while (!fs::exists(ses.ctrl / "done_sparse") && Clock::now() < until) std::this_thread::sleep_for(20ms);
        std::string pix_err;
        const bool exact = ses.verify_pixels_exact(1920, 1080, pix_err, 12000);
        const auto stats = ses.stats_json(cfg.client_bin);
        const auto wire_s2c = shaper.s2c_bytes();
        const double adm_p95 = extract_timer_field(stats, "admission_ms", "p95");
        const double asm_p95 = extract_timer_field(stats, "assembly_ms", "p95");
        const double dec_p95 = extract_timer_field(stats, "lz4_decode_ms", "p95");
        const double cmt_p95 = extract_timer_field(stats, "qt_commit_ms", "p95");
        const auto leaks = ses.shutdown_and_check_leaks();
        shaper.stop();

        ScenarioResult sc;
        sc.name = "E2_sparse_disjoint";
        sc.profile = prof_code;
        sc.passed = exact && leaks.empty();
        sc.metrics["wire_s2c_bytes"] = static_cast<double>(wire_s2c);
        sc.metrics["admission_p95_ms"] = adm_p95;
        sc.metrics["assembly_p95_ms"] = asm_p95;
        sc.metrics["decode_p95_ms"] = dec_p95;
        sc.metrics["qt_commit_p95_ms"] = cmt_p95;
        sc.detail = exact && leaks.empty() ? "pixel-exact 1080p opposite corners" : (pix_err + " " + leaks);
        report.scenarios.push_back(sc);

        if (std::string_view(prof_code) == "N00") {
            report.gates.push_back({"PERF-05", "Live N00 admission_ms p95", adm_p95 >= 0.0 && adm_p95 <= 1.0,
                                    adm_p95, 1.0, "ms", "sparse 1080p"});
            report.gates.push_back({"PERF-06", "Live N00 assembly_ms p95", asm_p95 >= 0.0 && asm_p95 <= 0.5,
                                    asm_p95, 0.5, "ms", "sparse 1080p"});
            report.gates.push_back({"PERF-07", "Live N00 sparse decode_ms p95", dec_p95 >= 0.0 && dec_p95 <= 0.5,
                                    dec_p95, 0.5, "ms", "sparse 1080p"});
            report.gates.push_back({"PERF-08", "Live N00 sparse qt_commit_ms p95", cmt_p95 >= 0.0 && cmt_p95 <= 1.0,
                                    cmt_p95, 1.0, "ms", "sparse 1080p"});
        }
    }
}

void run_e3_open_loop_latency(const BenchConfig& cfg, const LoopbackSshd& sshd, BenchReport& report) {
    bool all_perf09_ok = true;
    double worst_over_rtt_p99 = 0.0;
    for (const char* prof_code : {"N00", "N01", "N02", "N03", "N04", "N05", "N07"}) {
        const std::string sname = std::string("E3_open_loop_") + prof_code;
        if (!want_scenario(cfg, sname)) continue;
        const auto prof = s06_profile(prof_code);
        const int runs = (std::string_view(prof_code) == "N00" || std::string_view(prof_code) == "N02" ||
                          std::string_view(prof_code) == "N04") ? cfg.repeats : 1;
        SampleSeries combined;
        std::uint64_t total_wire = 0;
        bool exact_all = true;
        std::string last_err;

        for (int rep = 0; rep < runs; ++rep) {
            NetShaper shaper(sshd.port, prof);
            check(shaper.start(), "start E3 shaper");
            LiveSession ses;
            check(ses.launch(cfg.self_bin, cfg.client_bin, sshd, shaper.listen_port(),
                             "normal", 1024, 720, 1280, 900, "XGSBench-E3"), "launch E3");
            XSetInputFocus(ses.local_disp, ses.local_win, RevertToParent, CurrentTime);
            XSync(ses.local_disp, False);
            const KeyCode key_a = XKeysymToKeycode(ses.local_disp, XK_a);

            const int warmup = 15;
            const int measure = cfg.open_loop_tokens;
            const int total = warmup + measure;
            const double interval_ms = prof.rtt_ms >= 200 ? 40.0 : 25.0;
            std::vector<Clock::time_point> sent_at(static_cast<std::size_t>(total + 1));

            // Dedicated local X11 watcher on same steady_clock (zero cross-host subtraction).
            std::atomic<bool> stop_watch{false};
            std::atomic<std::uint32_t> max_seen{0};
            std::vector<Clock::time_point> seen_at(static_cast<std::size_t>(total + 1));
            std::thread watcher([&] {
                Display* wd = XOpenDisplay(ses.local_sup->resources().display.c_str());
                if (!wd) return;
                std::uint32_t prev = 0;
                while (!stop_watch.load(std::memory_order_acquire)) {
                    auto* img = XGetImage(wd, ses.local_win, 32, 32, 1, 1, AllPlanes, ZPixmap);
                    if (img) {
                        const auto dec = decode_seq_pixel(XGetPixel(img, 0, 0));
                        XDestroyImage(img);
                        if (dec && *dec > prev && *dec <= static_cast<std::uint32_t>(total)) {
                            const auto now = Clock::now();
                            for (std::uint32_t s = prev + 1; s <= *dec; ++s) seen_at[s] = now;
                            prev = *dec;
                            max_seen.store(prev, std::memory_order_release);
                        }
                    }
                    std::this_thread::sleep_for(500us);
                }
                XCloseDisplay(wd);
            });

            shaper.reset_counters();
            const auto sched_start = Clock::now();
            for (int s = 1; s <= total; ++s) {
                const auto target = sched_start + std::chrono::microseconds(
                    static_cast<long long>(static_cast<double>(s - 1) * interval_ms * 1000.0));
                while (Clock::now() < target) std::this_thread::sleep_for(250us);
                sent_at[static_cast<std::size_t>(s)] = Clock::now();
                XTestFakeKeyEvent(ses.local_disp, key_a, True, CurrentTime);
                XTestFakeKeyEvent(ses.local_disp, key_a, False, CurrentTime);
                XFlush(ses.local_disp);
            }
            const auto wait_end = Clock::now() + std::chrono::milliseconds(prof.rtt_ms * 4 + 3000);
            while (max_seen.load(std::memory_order_acquire) < static_cast<std::uint32_t>(total) &&
                   Clock::now() < wait_end) {
                std::this_thread::sleep_for(5ms);
            }
            stop_watch.store(true, std::memory_order_release);
            watcher.join();

            for (int s = warmup + 1; s <= total; ++s) {
                const auto idx = static_cast<std::size_t>(s);
                if (seen_at[idx] != Clock::time_point{} && seen_at[idx] >= sent_at[idx]) {
                    const double ms = std::chrono::duration<double, std::milli>(seen_at[idx] - sent_at[idx]).count();
                    combined.record(ms, interval_ms);
                } else {
                    combined.record_missed();
                }
            }
            total_wire += shaper.s2c_bytes();
            std::string err;
            if (!ses.verify_pixels_exact(1024, 720, err, 8000)) {
                exact_all = false;
                last_err = err;
            }
            const auto leaks = ses.shutdown_and_check_leaks();
            if (!leaks.empty()) {
                exact_all = false;
                last_err += " " + leaks;
            }
            shaper.stop();
        }

        const auto rq = combined.raw_summary();
        const auto cq = combined.co_summary();
        // Wire v1 requires 2 RTTs (Input+Offer, Admit+Data) per S06 section 6.
        const double wire_floor = 2.0 * static_cast<double>(prof.rtt_ms);
        const bool within_s06 = cq.missed == 0 && cq.p50 <= wire_floor + 50.0 &&
                                cq.p95 <= wire_floor + 150.0 && cq.p99 <= wire_floor + 300.0;
        if (!within_s06) all_perf09_ok = false;
        worst_over_rtt_p99 = std::max(worst_over_rtt_p99, cq.p99 - wire_floor);

        ScenarioResult sc;
        sc.name = "E3_open_loop_latency";
        sc.profile = prof_code;
        sc.passed = exact_all && within_s06;
        sc.raw_latency = rq;
        sc.co_latency = cq;
        sc.metrics["wire_s2c_bytes"] = static_cast<double>(total_wire / static_cast<std::uint64_t>(runs));
        sc.detail = sc.passed ? "S06 2*RTT envelope + pixel-exact" : ("failed S06 or oracle: " + last_err);
        report.scenarios.push_back(sc);
    }
    report.gates.push_back({"PERF-09", "Open-loop CO latency across N00-N05/N07 (p99 - 2*RTT)",
                            all_perf09_ok, worst_over_rtt_p99, 300.0, "ms",
                            "p50<=2*RTT+50, p95<=2*RTT+150, p99<=2*RTT+300, missed==0"});
}

void run_e4_high_entropy_4k(const BenchConfig& cfg, const LoopbackSshd& sshd, BenchReport& report) {
    if (!want_scenario(cfg, "E4_high_entropy_4k")) return;
    NetShaper shaper(sshd.port, s06_profile("N00"));
    check(shaper.start(), "start E4 shaper");
    LiveSession ses;
    check(ses.launch(cfg.self_bin, cfg.client_bin, sshd, shaper.listen_port(),
                     "borderless", 3840, 2160, 3840, 2160, "XGSBench-E4", 60), "launch E4 4K");
    (void)write_text_file((ses.ctrl / "cmd_noise").string(), "1");
    const auto until = Clock::now() + 25s;
    while (!fs::exists(ses.ctrl / "done_noise") && Clock::now() < until) std::this_thread::sleep_for(25ms);
    std::string err;
    const bool exact = ses.verify_pixels_exact(3840, 2160, err, 20000);
    const auto stats = ses.stats_json(cfg.client_bin);
    const double out_credit = extract_json_metric(stats, "credit_outstanding_B");
    const auto leaks = ses.shutdown_and_check_leaks();
    shaper.stop();

    const bool pass = exact && leaks.empty() && out_credit == 0.0;
    ScenarioResult sc;
    sc.name = "E4_high_entropy_4k";
    sc.profile = "N00";
    sc.passed = pass;
    sc.metrics["wire_s2c_bytes"] = static_cast<double>(shaper.s2c_bytes());
    sc.metrics["credit_outstanding_B"] = out_credit;
    sc.detail = pass ? "3840x2160 noise exact + 0 credit leak" : (err + " " + leaks);
    report.scenarios.push_back(sc);
    report.gates.push_back({"PERF-11", "4K UHD max-legal-image noise exact commit", pass,
                            pass ? 0.0 : 1.0, 0.0, "errors", sc.detail});
}

void run_e5_resize_refresh_and_e6_stall(const BenchConfig& cfg, const LoopbackSshd& sshd, BenchReport& report) {
    if (want_scenario(cfg, "E5_resize_refresh")) {
        NetShaper shaper(sshd.port, s06_profile("N02"));
        check(shaper.start(), "start E5 shaper");
        LiveSession ses;
        check(ses.launch(cfg.self_bin, cfg.client_bin, sshd, shaper.listen_port(),
                         "normal", 800, 600, 1280, 900, "XGSBench-E5"), "launch E5");
        (void)write_text_file((ses.ctrl / "cmd_resize_storm").string(), "1");
        const auto until = Clock::now() + 20s;
        while (!fs::exists(ses.ctrl / "done_resize_storm") && Clock::now() < until) std::this_thread::sleep_for(25ms);
        const auto dims = read_text_file((ses.ctrl / "done_resize_storm").string()).value_or("800x600");
        unsigned fw = 800, fh = 600;
        const auto xpos = dims.find('x');
        if (xpos != std::string::npos) {
            fw = static_cast<unsigned>(std::strtoul(dims.substr(0, xpos).c_str(), nullptr, 10));
            fh = static_cast<unsigned>(std::strtoul(dims.substr(xpos + 1).c_str(), nullptr, 10));
        }
        std::string err;
        const bool exact = ses.verify_pixels_exact(fw, fh, err, 10000);
        const auto leaks = ses.shutdown_and_check_leaks();
        shaper.stop();
        ScenarioResult sc{"E5_resize_refresh_storm", "N02", exact && leaks.empty(), {}, {}, {},
                          exact && leaks.empty() ? "12 resizes converged pixel-exact" : (err + " " + leaks)};
        report.scenarios.push_back(sc);
    }

    if (want_scenario(cfg, "E6_stall_recovery")) {
        NetShaper shaper(sshd.port, s06_profile("N09"));
        check(shaper.start(), "start E6 shaper");
        LiveSession ses;
        check(ses.launch(cfg.self_bin, cfg.client_bin, sshd, shaper.listen_port(),
                         "normal", 1024, 720, 1280, 900, "XGSBench-E6"), "launch E6");
        shaper.trigger_stall(4000);
        (void)write_text_file((ses.ctrl / "cmd_sparse").string(), "1");
        const auto until = Clock::now() + 20s;
        while (!fs::exists(ses.ctrl / "done_sparse") && Clock::now() < until) std::this_thread::sleep_for(25ms);
        std::string err;
        const bool exact = ses.verify_pixels_exact(1024, 720, err, 12000);
        const auto leaks = ses.shutdown_and_check_leaks();
        shaper.stop();
        ScenarioResult sc{"E6_stall_recovery", "N09", exact && leaks.empty(), {}, {}, {},
                          exact && leaks.empty() ? "survived 4s whole-link stall + pixel-exact" : (err + " " + leaks)};
        report.scenarios.push_back(sc);
    }
}

void run_e7_concurrency_and_e8_soak(const BenchConfig& cfg, const LoopbackSshd& sshd, BenchReport& report) {
    if (want_scenario(cfg, "E7_concurrency_5")) {
        NetShaper shaper(sshd.port, s06_profile("N02"));
        check(shaper.start(), "start E7 shared shaper");
        std::vector<std::unique_ptr<LiveSession>> sessions;
        bool launched_all = true;
        for (int i = 0; i < 5; ++i) {
            auto s = std::make_unique<LiveSession>();
            const std::string mode = i == 0 ? "normal" : "noisy";
            if (!s->launch(cfg.self_bin, cfg.client_bin, sshd, shaper.listen_port(),
                           mode, 800, 600, 1024, 768, "XGSBench-C" + std::to_string(i), 60)) {
                launched_all = false;
                break;
            }
            sessions.push_back(std::move(s));
        }
        bool all_ok = launched_all && sessions.size() == 5;
        std::string detail;
        if (all_ok) {
            std::this_thread::sleep_for(2s);
            std::string err;
            if (!sessions[0]->verify_pixels_exact(800, 600, err, 12000)) {
                all_ok = false;
                detail = err;
            }
        }
        for (auto& s : sessions) {
            const auto lk = s->shutdown_and_check_leaks();
            if (!lk.empty()) { all_ok = false; detail += " " + lk; }
        }
        shaper.stop();
        ScenarioResult sc{"E7_concurrency_5_sessions", "N02", all_ok, {}, {}, {},
                          all_ok ? "5 concurrent sessions over shared 20Mbps + clean teardown" : detail};
        report.scenarios.push_back(sc);
        report.gates.push_back({"PERF-12", "5 simultaneous sessions shared bottleneck", all_ok,
                                all_ok ? 5.0 : 0.0, 5.0, "sessions", sc.detail});
    }

    if (want_scenario(cfg, "E8_soak_leak")) {
        NetShaper shaper(sshd.port, s06_profile("N00"));
        check(shaper.start(), "start E8 shaper");
        LiveSession ses;
        check(ses.launch(cfg.self_bin, cfg.client_bin, sshd, shaper.listen_port(),
                         "normal", 1024, 720, 1280, 900, "XGSBench-E8"), "launch E8");
        ProcTreeProbe probe({::getpid()});
        (void)write_text_file((ses.ctrl / "cmd_soak").string(), "1");
        const auto until = Clock::now() + 25s;
        while (!fs::exists(ses.ctrl / "done_soak") && Clock::now() < until) {
            (void)probe.sample_now();
            std::this_thread::sleep_for(50ms);
        }
        std::string err;
        const bool exact = ses.verify_pixels_exact(1024, 720, err, 10000);
        const auto& series = probe.pss_series_kib();
        const std::size_t skip = series.size() / 2;
        const std::size_t steady_n = series.size() > skip ? series.size() - skip : 0;
        const double slope_per_sample = steady_n > 4
            ? linear_slope(std::span<const double>(series.data() + skip, steady_n)) : 0.0;
        const double updates_per_sample = steady_n > 0 ? 750.0 / static_cast<double>(steady_n) : 1.0;
        const double slope = slope_per_sample / std::max(1.0, updates_per_sample);
        const auto leaks = ses.shutdown_and_check_leaks();
        shaper.stop();

        const bool pass = exact && leaks.empty() && slope <= 0.5;
        ScenarioResult sc{"E8_soak_leak_check", "N00", pass, {}, {}, {},
                          pass ? "1500 updates stable PSS" : (err + " " + leaks)};
        sc.metrics["pss_slope_kib"] = slope;
        sc.metrics["peak_pss_kib"] = static_cast<double>(probe.peak_pss_kib());
        report.scenarios.push_back(sc);
        report.gates.push_back({"PERF-13", "Sustained soak PSS leak slope", pass,
                                slope, 0.5, "KiB/update", "peak_pss=" + std::to_string(probe.peak_pss_kib()) + "KiB"});
    }
}

void run_chaos_suite(const BenchConfig& cfg, const LoopbackSshd& sshd, BenchReport& report) {
    if (want_scenario(cfg, "CHAOS_01_odd_width")) {
        bool ok = true;
        std::string detail;
        for (const auto& [w, h] : std::vector<std::pair<unsigned, unsigned>>{{137, 91}, {3, 2}}) {
            NetShaper shaper(sshd.port, s06_profile("N00"));
            check(shaper.start(), "start C1 shaper");
            LiveSession ses;
            if (!ses.launch(cfg.self_bin, cfg.client_bin, sshd, shaper.listen_port(),
                            "normal", w, h, 640, 480, "XGSBench-C1")) {
                ok = false; detail = "launch failed";
            } else {
                std::string err;
                if (!ses.verify_pixels_exact(w, h, err, 6000)) { ok = false; detail = err; }
                const auto lk = ses.shutdown_and_check_leaks();
                if (!lk.empty()) { ok = false; detail += " " + lk; }
            }
            shaper.stop();
        }
        report.gates.push_back({"CHAOS-01", "Odd widths (137x91, 3x2) exact pixels", ok,
                                ok ? 0.0 : 1.0, 0.0, "errors", ok ? "exact" : detail});
    }

    if (want_scenario(cfg, "CHAOS_02_churn")) {
        NetShaper shaper(sshd.port, s06_profile("N00"));
        check(shaper.start(), "start C2 shaper");
        LiveSession ses;
        check(ses.launch(cfg.self_bin, cfg.client_bin, sshd, shaper.listen_port(),
                         "normal", 800, 600, 1024, 768, "XGSBench-C2"), "launch C2");
        (void)write_text_file((ses.ctrl / "cmd_churn").string(), "1");
        const auto until = Clock::now() + 20s;
        while (!fs::exists(ses.ctrl / "done_churn") && Clock::now() < until) std::this_thread::sleep_for(25ms);
        std::string err;
        const bool exact = ses.verify_pixels_exact(800, 600, err, 8000);
        const auto lk = ses.shutdown_and_check_leaks();
        shaper.stop();
        report.gates.push_back({"CHAOS-02", "50-window transient XID churn", exact && lk.empty(),
                                exact && lk.empty() ? 0.0 : 1.0, 0.0, "errors",
                                exact && lk.empty() ? "50 churned cleanly" : (err + " " + lk)});
    }

    if (want_scenario(cfg, "CHAOS_03_stuck_key")) {
        NetShaper shaper(sshd.port, s06_profile("N00"));
        check(shaper.start(), "start C3 shaper");
        LiveSession ses;
        check(ses.launch(cfg.self_bin, cfg.client_bin, sshd, shaper.listen_port(),
                         "normal", 800, 600, 1024, 768, "XGSBench-C3"), "launch C3");
        XSetInputFocus(ses.local_disp, ses.local_win, RevertToParent, CurrentTime);
        XSync(ses.local_disp, False);
        const KeyCode key_a = XKeysymToKeycode(ses.local_disp, XK_a);
        XTestFakeKeyEvent(ses.local_disp, key_a, True, CurrentTime);
        XFlush(ses.local_disp);
        std::this_thread::sleep_for(80ms);
        (void)write_text_file((ses.ctrl / "cmd_stuck_key").string(), "1");
        const auto until = Clock::now() + 10s;
        while (!fs::exists(ses.ctrl / "done_stuck_key") && Clock::now() < until) std::this_thread::sleep_for(20ms);
        XTestFakeKeyEvent(ses.local_disp, key_a, False, CurrentTime);
        XFlush(ses.local_disp);
        const int stuck = std::atoi(read_text_file((ses.ctrl / "done_stuck_key").string()).value_or("99").c_str());
        const auto lk = ses.shutdown_and_check_leaks();
        shaper.stop();
        report.gates.push_back({"CHAOS-03", "Stuck-key release on window withdraw", stuck == 0 && lk.empty(),
                                static_cast<double>(stuck), 0.0, "stuck_keys",
                                stuck == 0 && lk.empty() ? "0 stuck keys" : lk});
    }

    if (want_scenario(cfg, "CHAOS_04_asymmetric_blackhole")) {
        NetShaper shaper(sshd.port, s06_profile("N10"));
        check(shaper.start(), "start C4 shaper");
        LiveSession ses;
        check(ses.launch(cfg.self_bin, cfg.client_bin, sshd, shaper.listen_port(),
                         "normal", 800, 600, 1024, 768, "XGSBench-C4"), "launch C4");
        shaper.set_blackhole(false, true);
        (void)write_text_file((ses.ctrl / "cmd_token").string(), "42");
        std::this_thread::sleep_for(2000ms);
        shaper.set_blackhole(false, false);
        std::string err1;
        const bool ok1 = ses.verify_pixels_exact(800, 600, err1, 8000);
        shaper.set_blackhole(true, false);
        (void)write_text_file((ses.ctrl / "cmd_token").string(), "43");
        std::this_thread::sleep_for(2000ms);
        shaper.set_blackhole(false, false);
        std::string err2;
        const bool ok2 = ses.verify_pixels_exact(800, 600, err2, 8000);
        const auto lk = ses.shutdown_and_check_leaks();
        shaper.stop();
        const bool pass = ok1 && ok2 && lk.empty();
        report.gates.push_back({"CHAOS-04", "Asymmetric N10 directional blackholes", pass,
                                pass ? 0.0 : 1.0, 0.0, "errors",
                                pass ? "S->C and C->S recovered exact" : (err1 + " " + err2 + " " + lk)});
    }

    if (want_scenario(cfg, "CHAOS_05_sigkill")) {
        NetShaper shaper(sshd.port, s06_profile("N00"));
        check(shaper.start(), "start C5 shaper");
        LiveSession ses;
        check(ses.launch(cfg.self_bin, cfg.client_bin, sshd, shaper.listen_port(),
                         "normal", 800, 600, 1024, 768, "XGSBench-C5"), "launch C5");
        const pid_t fpid = static_cast<pid_t>(
            std::atoi(read_text_file((ses.ctrl / "pid").string()).value_or("0").c_str()));
        if (fpid > 0) ::kill(fpid, SIGKILL);
        std::this_thread::sleep_for(600ms);
        const auto lk = ses.shutdown_and_check_leaks();
        shaper.stop();
        report.gates.push_back({"CHAOS-05", "Mid-session SIGKILL cleanup", fpid > 0 && lk.empty(),
                                lk.empty() ? 0.0 : 1.0, 0.0, "leaks", lk.empty() ? "clean teardown" : lk});
    }

    if (want_scenario(cfg, "CHAOS_06_zero_leaks")) {
        bool all_clean = true;
        for (const auto& g : report.gates) {
            if (!g.passed) all_clean = false;
        }
        report.gates.push_back({"CHAOS-06", "Zero pixel mismatches and zero leaks across suite", all_clean,
                                all_clean ? 0.0 : 1.0, 0.0, "errors",
                                all_clean ? "all scenarios clean" : "earlier gate reported failure"});
    }
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 7 && std::string_view(argv[1]) == "--fixture") {
            return run_fixture(argv[2], argv[3],
                               static_cast<unsigned>(std::strtoul(argv[4], nullptr, 10)),
                               static_cast<unsigned>(std::strtoul(argv[5], nullptr, 10)),
                               argv[6]);
        }

        BenchConfig cfg;
        cfg.self_bin = fs::canonical(argv[0]).string();
        for (int i = 1; i + 1 < argc; i += 2) {
            const std::string_view arg(argv[i]);
            if (arg == "--client-bin") cfg.client_bin = argv[i + 1];
            else if (arg == "--server-bin") cfg.server_bin = argv[i + 1];
            else if (arg == "--out-dir") cfg.out_dir = argv[i + 1];
            else if (arg == "--revision") cfg.revision = argv[i + 1];
            else if (arg == "--filter") cfg.filter = argv[i + 1];
            else if (arg == "--tokens") cfg.open_loop_tokens = std::atoi(argv[i + 1]);
            else if (arg == "--repeats") cfg.repeats = std::max(1, std::atoi(argv[i + 1]));
        }
        if (cfg.client_bin.empty() || cfg.server_bin.empty()) {
            std::cerr << "Usage: xgshell-bench-e2e --client-bin PATH --server-bin PATH "
                         "[--out-dir DIR] [--revision REV] [--filter SUBSTR] [--tokens N] [--repeats N]\n";
            return 2;
        }

        LoopbackSshd sshd;
        sshd.start(cfg.server_bin);

        BenchReport report;
        report.suite = "e2e";
        report.revision = cfg.revision;
        report.environment = host_environment_summary();

        run_e1_idle(cfg, sshd, report);
        run_e2_sparse_disjoint(cfg, sshd, report);
        run_e3_open_loop_latency(cfg, sshd, report);
        run_e4_high_entropy_4k(cfg, sshd, report);
        run_e5_resize_refresh_and_e6_stall(cfg, sshd, report);
        run_e7_concurrency_and_e8_soak(cfg, sshd, report);
        run_chaos_suite(cfg, sshd, report);

        std::cout << report.to_markdown() << '\n';
        if (!cfg.out_dir.empty()) {
            fs::create_directories(cfg.out_dir);
            (void)write_text_file(cfg.out_dir + "/summary.json", report.to_json());
            (void)write_text_file(cfg.out_dir + "/metrics.csv", report.to_csv());
            (void)write_text_file(cfg.out_dir + "/verdict.md", report.to_markdown());
            (void)write_text_file(cfg.out_dir + "/environment.txt", report.environment + "\n");
        }
        return report.all_passed() ? 0 : 1;
    } catch (const std::exception& err) {
        std::cerr << "e2e_bench error: " << err.what() << '\n';
        return 1;
    }
}
